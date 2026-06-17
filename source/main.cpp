#include <switch.h>
#include <curl/curl.h>
#include <switch/runtime/util/utf.h>
#include <switch/services/pl.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "qrcodegen.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <climits>
#include <map>
#include <exception>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

constexpr const char* kConfigDir = "sdmc:/config/quark-drive";
constexpr const char* kConfigPath = "sdmc:/config/quark-drive/config.ini";
constexpr const char* kLastErrorPath = "sdmc:/config/quark-drive/last_error.txt";
constexpr const char* kLegacyConfigPath = "sdmc:/switch/quark-drive/config.ini";
constexpr const char* kDefaultDownloadDir = "sdmc:/quark-drive/downloads";
constexpr const char* kBrowserUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/124.0 Safari/537.36";
constexpr const char* kQuarkDriveUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) quark-cloud-drive/2.5.20 Chrome/100.0.4896.160 "
    "Electron/18.3.5.4-b478491100 Safari/537.36 Channel/pckk_other_ch";
constexpr int kVisibleRows = 11;

struct Config {
    std::string cookie;
    std::string root_fid = "0";
    std::string download_dir = kDefaultDownloadDir;
    std::string api_base = "https://drive-pc.quark.cn/1/clouddrive";
    bool tls_verify = false;
    int qr_timeout = 300;
};

struct FileItem {
    std::string fid;
    std::string name;
    bool is_dir = false;
    unsigned long long size = 0;
};

struct Crumb {
    std::string fid;
    std::string name;
};

std::string utf8_prefix(const std::string& value, size_t max_bytes);

std::string trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(start, end - start);
}

std::string compact_line(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    bool pending_space = false;
    for (unsigned char ch : value) {
        if (ch <= 0x20 || ch == 0x7f) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(ch));
    }
    return trim(out);
}

std::string xml_text(const std::string& value, const char* tag) {
    std::string open = std::string("<") + tag + ">";
    std::string close = std::string("</") + tag + ">";
    size_t start = value.find(open);
    if (start == std::string::npos) {
        return {};
    }
    start += open.size();
    size_t end = value.find(close, start);
    if (end == std::string::npos) {
        return {};
    }
    return compact_line(value.substr(start, end - start));
}

std::string summarize_http_body(const std::string& body) {
    std::string code = xml_text(body, "Code");
    std::string message = xml_text(body, "Message");
    if (!code.empty() || !message.empty()) {
        if (code.empty()) {
            return utf8_prefix(message, 160);
        }
        if (message.empty()) {
            return utf8_prefix(code, 160);
        }
        return utf8_prefix(code + ": " + message, 160);
    }
    return utf8_prefix(compact_line(body), 160);
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string read_file_text(const char* path) {
    FILE* file = std::fopen(path, "rb");
    if (!file) {
        return {};
    }
    std::fseek(file, 0, SEEK_END);
    long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size < 0) {
        std::fclose(file);
        return {};
    }
    std::string data;
    data.resize(static_cast<size_t>(size));
    if (size > 0) {
        std::fread(&data[0], 1, static_cast<size_t>(size), file);
    }
    std::fclose(file);
    return data;
}

bool write_file_text(const char* path, const std::string& data) {
    FILE* file = std::fopen(path, "wb");
    if (!file) {
        return false;
    }
    const size_t written = std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);
    return written == data.size();
}

bool path_exists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

bool save_config(const Config& cfg, std::string& error);

bool make_dir_recursive(std::string path) {
    if (path.empty()) {
        return false;
    }
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }

    for (size_t i = 0; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        std::string part = path.substr(0, i);
        if (part.empty() || part == "sdmc:" || part.back() == ':') {
            continue;
        }
        if (mkdir(part.c_str(), 0777) != 0 && errno != EEXIST) {
            return false;
        }
    }
    return true;
}

bool load_config(Config& cfg, std::string& error) {
    std::string text = read_file_text(kConfigPath);
    bool loaded_legacy = false;
    if (text.empty()) {
        text = read_file_text(kLegacyConfigPath);
        loaded_legacy = !text.empty();
    }
    if (text.empty()) {
        error = "缺少配置文件：" + std::string(kConfigPath);
        return false;
    }

    size_t pos = 0;
    while (pos <= text.size()) {
        size_t next = text.find('\n', pos);
        std::string line = text.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        pos = next == std::string::npos ? text.size() + 1 : next + 1;

        std::string stripped = trim(line);
        if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';') {
            continue;
        }
        size_t equals = stripped.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        std::string key = lower_copy(trim(stripped.substr(0, equals)));
        std::string value = trim(stripped.substr(equals + 1));

        if (key == "cookie") {
            cfg.cookie = value;
        } else if (key == "root_fid") {
            cfg.root_fid = value.empty() ? "0" : value;
        } else if (key == "download_dir") {
            cfg.download_dir = value.empty() ? kDefaultDownloadDir : value;
        } else if (key == "api_base") {
            cfg.api_base = value.empty() ? cfg.api_base : value;
        } else if (key == "tls_verify") {
            std::string low = lower_copy(value);
            cfg.tls_verify = low == "1" || low == "true" || low == "yes" || low == "on";
        } else if (key == "qr_timeout") {
            char* end = nullptr;
            long timeout = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && timeout >= 30 && timeout <= 900) {
                cfg.qr_timeout = static_cast<int>(timeout);
            }
        }
    }

    while (!cfg.api_base.empty() && cfg.api_base.back() == '/') {
        cfg.api_base.pop_back();
    }

    if (loaded_legacy) {
        std::string save_error;
        save_config(cfg, save_error);
    }

    return true;
}

bool save_config(const Config& cfg, std::string& error) {
    make_dir_recursive(kConfigDir);
    std::string text;
    text += "# cookie 为空时会在 Switch 上扫码登录。\n";
    text += "# 请保管好本文件，Cookie 等同于账号会话凭证。\n";
    text += "cookie=" + cfg.cookie + "\n";
    text += "qr_timeout=" + std::to_string(cfg.qr_timeout) + "\n";
    text += "root_fid=" + (cfg.root_fid.empty() ? "0" : cfg.root_fid) + "\n";
    text += "download_dir=" + (cfg.download_dir.empty() ? std::string(kDefaultDownloadDir) : cfg.download_dir) + "\n";
    text += "tls_verify=" + std::string(cfg.tls_verify ? "true" : "false") + "\n";
    text += "api_base=" + (cfg.api_base.empty() ? std::string("https://drive-pc.quark.cn/1/clouddrive") : cfg.api_base) + "\n";

    if (!write_file_text(kConfigPath, text)) {
        error = "无法写入 " + std::string(kConfigPath);
        return false;
    }
    return true;
}

void write_default_config_if_missing() {
    if (path_exists(kConfigPath)) {
        return;
    }
    if (path_exists(kLegacyConfigPath)) {
        return;
    }
    make_dir_recursive(kConfigDir);
    const char* sample =
        "# cookie 为空时会在 Switch 上扫码登录。\n"
        "# 如需手动登录，可把夸克网页 Cookie 粘贴到 cookie= 后面。\n"
        "cookie=\n"
        "qr_timeout=300\n"
        "root_fid=0\n"
        "download_dir=sdmc:/quark-drive/downloads\n"
        "tls_verify=false\n"
        "api_base=https://drive-pc.quark.cn/1/clouddrive\n";
    write_file_text(kConfigPath, sample);
}

void wait_for_exit(PadState& pad) {
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
            break;
        }
        svcSleepThread(50'000'000);
    }
}

std::string utf8_prefix(const std::string& value, size_t max_bytes) {
    if (value.size() <= max_bytes) {
        return value;
    }
    if (max_bytes <= 3) {
        return value.substr(0, max_bytes);
    }
    size_t cut = max_bytes - 3;
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return value.substr(0, cut) + "...";
}

std::string human_size(unsigned long long bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024.0;
        ++unit;
    }

    char buffer[32];
    if (unit == 0) {
        std::snprintf(buffer, sizeof(buffer), "%llu %s", bytes, units[unit]);
    } else if (value >= 100.0) {
        std::snprintf(buffer, sizeof(buffer), "%.0f %s", value, units[unit]);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unit]);
    }
    return buffer;
}

std::string path_display(const std::vector<Crumb>& crumbs) {
    std::string path = "/";
    for (size_t i = 1; i < crumbs.size(); ++i) {
        if (path.size() > 1) {
            path += "/";
        }
        path += crumbs[i].name;
    }
    return path;
}

std::string sanitize_filename(const std::string& input) {
    std::string output;
    output.reserve(input.size());
    for (unsigned char ch : input) {
        if (ch < 32 || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            output.push_back('_');
        } else {
            output.push_back(static_cast<char>(ch));
        }
    }
    output = trim(output);
    return output.empty() ? "download.bin" : output;
}

std::string join_path(std::string dir, const std::string& name) {
    if (dir.empty()) {
        return name;
    }
    if (dir.back() != '/') {
        dir.push_back('/');
    }
    return dir + name;
}

std::string unique_path(const std::string& dir, const std::string& filename) {
    std::string safe = sanitize_filename(filename);
    std::string candidate = join_path(dir, safe);
    if (!path_exists(candidate)) {
        return candidate;
    }

    std::string stem = safe;
    std::string ext;
    size_t dot = safe.find_last_of('.');
    if (dot != std::string::npos && dot != 0) {
        stem = safe.substr(0, dot);
        ext = safe.substr(dot);
    }

    for (int i = 1; i < 1000; ++i) {
        char suffix[32];
        std::snprintf(suffix, sizeof(suffix), " (%d)", i);
        candidate = join_path(dir, stem + suffix + ext);
        if (!path_exists(candidate)) {
            return candidate;
        }
    }
    return join_path(dir, stem + " (copy)" + ext);
}

class Ui {
public:
    Ui() = default;
    ~Ui() { shutdown(); }

    bool init() {
        if (plInitialize(PlServiceType_User) != 0) {
            return false;
        }
        pl_ok_ = true;

        if (FT_Init_FreeType(&ft_library_) != 0) {
            shutdown();
            return false;
        }
        ft_ok_ = true;

        load_face(PlSharedFontType_Standard);
        load_face(PlSharedFontType_ChineseSimplified);
        load_face(PlSharedFontType_ChineseTraditional);
        load_face(PlSharedFontType_NintendoExt);

        if (faces_.empty()) {
            shutdown();
            return false;
        }

        framebufferCreate(&fb_, nwindowGetDefault(), kScreenWidth, kScreenHeight, PIXEL_FORMAT_RGBA_8888, 2);
        framebufferMakeLinear(&fb_);
        fb_ok_ = true;
        return true;
    }

    void shutdown() {
        if (fb_ok_) {
            framebufferClose(&fb_);
            fb_ok_ = false;
        }
        for (auto& face : faces_) {
            if (face.face) {
                FT_Done_Face(face.face);
                face.face = nullptr;
            }
        }
        faces_.clear();
        if (ft_ok_) {
            FT_Done_FreeType(ft_library_);
            ft_ok_ = false;
        }
        if (pl_ok_) {
            plExit();
            pl_ok_ = false;
        }
    }

    void drawBrowser(const std::vector<Crumb>& crumbs, const std::vector<FileItem>& items,
                     int selected, int scroll, const std::string& status) {
        beginFrame();
        clear(kBg);
        drawTopBar("夸克网盘", path_display(crumbs));
        drawListPanel(crumbs, items, selected, scroll);
        drawBottomBar(status.empty() ? (std::to_string(items.size()) + " 项") : status);
        present();
    }

    void drawMessage(const std::string& title, const std::string& message, const std::string& footer = "按 + 退出") {
        beginFrame();
        clear(kBg);
        drawTopBar("夸克网盘", title);

        const int card_w = 920;
        const int card_h = 330;
        const int card_x = (kScreenWidth - card_w) / 2;
        const int card_y = 172;

        fillRect(card_x, card_y, card_w, card_h, kPanel);
        strokeRect(card_x, card_y, card_w, card_h, kBorder);
        fillRect(card_x, card_y, 8, card_h, kAccent);

        drawText(card_x + 34, card_y + 34, title, 30, kText);

        int y = card_y + 92;
        for (const std::string& line : splitLines(message)) {
            std::string clipped = fitText(line, 24, card_w - 68);
            drawText(card_x + 34, y, clipped, 24, kText);
            y += 34;
        }

        drawText(34, kScreenHeight - 54, footer, 20, kMuted);
        present();
    }

    void drawQrLogin(const std::string& qr_url, const std::string& status, int remaining) {
        beginFrame();
        clear(kBg);
        drawTopBar("夸克扫码登录", "请用手机夸克 App 扫码");

        const qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(qr_url.c_str(), qrcodegen::QrCode::Ecc::LOW);
        const int qr_modules = qr.getSize();
        const int module = 8;
        const int border = 4;
        const int qr_px = (qr_modules + border * 2) * module;
        const int panel_w = qr_px + 64;
        const int panel_h = qr_px + 150;
        const int panel_x = (kScreenWidth - panel_w) / 2;
        const int panel_y = 118;
        const int qr_x = panel_x + 32;
        const int qr_y = panel_y + 66;

        fillRect(panel_x, panel_y, panel_w, panel_h, kPanel);
        strokeRect(panel_x, panel_y, panel_w, panel_h, kBorder);
        fillRect(qr_x - 16, qr_y - 16, qr_px + 32, qr_px + 32, kWhite);

        for (int y = 0; y < qr_modules; ++y) {
            for (int x = 0; x < qr_modules; ++x) {
                if (qr.getModule(x, y)) {
                    fillRect(qr_x + x * module, qr_y + y * module, module, module, kBlack);
                }
            }
        }

        drawText(panel_x + 36, panel_y + qr_px + 84, "打开手机夸克 App 扫描二维码", 24, kText);
        drawText(panel_x + 36, panel_y + qr_px + 120, "剩余时间：" + std::to_string(remaining) + " 秒", 22, kMuted);
        drawBottomBar(status.empty() ? "等待手机确认登录..." : status);
        present();
    }

    void drawDownloadProgress(const std::string& name, unsigned long long now, unsigned long long total, bool cancelled) {
        beginFrame();
        clear(kBg);
        drawTopBar("正在下载", "");

        const int card_w = 980;
        const int card_h = 270;
        const int card_x = (kScreenWidth - card_w) / 2;
        const int card_y = 210;
        fillRect(card_x, card_y, card_w, card_h, kPanel);
        strokeRect(card_x, card_y, card_w, card_h, kBorder);
        fillRect(card_x, card_y, 8, card_h, kAccent);

        drawText(card_x + 36, card_y + 32, fitText(name, 28, card_w - 72), 28, kText);

        const int bar_x = card_x + 36;
        const int bar_y = card_y + 104;
        const int bar_w = card_w - 72;
        const int bar_h = 22;
        fillRect(bar_x, bar_y, bar_w, bar_h, kPanel2);
        if (total > 0) {
            const int filled = static_cast<int>((static_cast<double>(now) / static_cast<double>(total)) * bar_w);
            fillRect(bar_x, bar_y, std::clamp(filled, 0, bar_w), bar_h, kAccent);
        }
        strokeRect(bar_x, bar_y, bar_w, bar_h, kBorder);

        const std::string progress = human_size(now) + " / " + human_size(total);
        drawText(card_x + 36, card_y + 150, progress, 24, kMuted);
        drawText(card_x + 36, card_y + 190, cancelled ? "正在取消..." : "按 B 取消下载", 22, kMuted);
        drawBottomBar("正在保存到 SD 卡");
        present();
    }

private:
    struct FaceSlot {
        PlFontData shared {};
        FT_Face face = nullptr;
        int px = -1;
        bool loaded = false;
    };

    static constexpr int kScreenWidth = 1280;
    static constexpr int kScreenHeight = 720;

    static constexpr u32 kBg = RGBA8(13, 17, 24, 255);
    static constexpr u32 kPanel = RGBA8(20, 26, 36, 255);
    static constexpr u32 kPanel2 = RGBA8(28, 36, 48, 255);
    static constexpr u32 kBorder = RGBA8(52, 64, 82, 255);
    static constexpr u32 kText = RGBA8(243, 247, 250, 255);
    static constexpr u32 kMuted = RGBA8(160, 172, 190, 255);
    static constexpr u32 kAccent = RGBA8(66, 133, 244, 255);
    static constexpr u32 kAccent2 = RGBA8(90, 200, 250, 255);
    static constexpr u32 kWhite = RGBA8(255, 255, 255, 255);
    static constexpr u32 kBlack = RGBA8(0, 0, 0, 255);
    static constexpr u32 kDanger = RGBA8(237, 89, 78, 255);

    Framebuffer fb_ {};
    FT_Library ft_library_ {};
    std::vector<FaceSlot> faces_;
    bool fb_ok_ = false;
    bool ft_ok_ = false;
    bool pl_ok_ = false;
    u32* frame_ = nullptr;
    u32 stride_px_ = 0;

    bool load_face(PlSharedFontType type) {
        FaceSlot slot {};
        if (plGetSharedFontByType(&slot.shared, type) != 0) {
            return false;
        }
        const auto* font_data = reinterpret_cast<const FT_Byte*>(slot.shared.address);
        if (FT_New_Memory_Face(ft_library_, font_data, static_cast<FT_Long>(slot.shared.size), 0, &slot.face) != 0) {
            return false;
        }
        slot.loaded = true;
        slot.px = -1;
        faces_.push_back(slot);
        return true;
    }

    void beginFrame() {
        u32 stride = 0;
        frame_ = static_cast<u32*>(framebufferBegin(&fb_, &stride));
        stride_px_ = stride / sizeof(u32);
    }

    void present() {
        framebufferEnd(&fb_);
        frame_ = nullptr;
        stride_px_ = 0;
    }

    void clear(u32 color) {
        if (!frame_) return;
        std::fill_n(frame_, stride_px_ * kScreenHeight, color);
    }

    void putPixel(int x, int y, u32 color) {
        if (!frame_) return;
        if (x < 0 || y < 0 || x >= kScreenWidth || y >= kScreenHeight) return;
        frame_[y * stride_px_ + x] = color;
    }

    static u32 blend(u32 dst, u32 src, u8 alpha) {
        const u8 dr = dst & 0xff;
        const u8 dg = (dst >> 8) & 0xff;
        const u8 db = (dst >> 16) & 0xff;

        const u8 sr = src & 0xff;
        const u8 sg = (src >> 8) & 0xff;
        const u8 sb = (src >> 16) & 0xff;

        const u32 inv = 255 - alpha;
        const u8 r = static_cast<u8>((sr * alpha + dr * inv) / 255);
        const u8 g = static_cast<u8>((sg * alpha + dg * inv) / 255);
        const u8 b = static_cast<u8>((sb * alpha + db * inv) / 255);
        return RGBA8(r, g, b, 255);
    }

    void fillRect(int x, int y, int w, int h, u32 color) {
        if (!frame_ || w <= 0 || h <= 0) return;
        const int x0 = std::max(0, x);
        const int y0 = std::max(0, y);
        const int x1 = std::min(kScreenWidth, x + w);
        const int y1 = std::min(kScreenHeight, y + h);
        for (int yy = y0; yy < y1; ++yy) {
            u32* row = frame_ + yy * stride_px_;
            for (int xx = x0; xx < x1; ++xx) {
                row[xx] = color;
            }
        }
    }

    void strokeRect(int x, int y, int w, int h, u32 color) {
        fillRect(x, y, w, 1, color);
        fillRect(x, y + h - 1, w, 1, color);
        fillRect(x, y, 1, h, color);
        fillRect(x + w - 1, y, 1, h, color);
    }

    void drawGlyph(const FT_Bitmap& bitmap, int x, int y, u32 color) {
        if (!frame_ || bitmap.pixel_mode != FT_PIXEL_MODE_GRAY) return;
        for (int row = 0; row < static_cast<int>(bitmap.rows); ++row) {
            for (int col = 0; col < static_cast<int>(bitmap.width); ++col) {
                const int px = x + col;
                const int py = y + row;
                if (px < 0 || py < 0 || px >= kScreenWidth || py >= kScreenHeight) continue;
                const u8 alpha = bitmap.buffer[row * bitmap.pitch + col];
                if (!alpha) continue;
                frame_[py * stride_px_ + px] = blend(frame_[py * stride_px_ + px], color, alpha);
            }
        }
    }

    FaceSlot* pickFace(uint32_t cp) {
        for (auto& face : faces_) {
            if (face.face && FT_Get_Char_Index(face.face, cp) != 0) {
                return &face;
            }
        }
        if (!faces_.empty()) {
            return &faces_.front();
        }
        return nullptr;
    }

    void ensureSize(FaceSlot& face, int px) {
        if (face.px == px) return;
        FT_Set_Pixel_Sizes(face.face, 0, px);
        face.px = px;
    }

    int glyphAdvance(uint32_t cp, int px) {
        FaceSlot* face = pickFace(cp);
        if (!face) return px / 2;
        ensureSize(*face, px);
        const FT_UInt glyph_index = FT_Get_Char_Index(face->face, cp);
        if (glyph_index == 0) return px / 2;
        if (FT_Load_Glyph(face->face, glyph_index, FT_LOAD_DEFAULT) != 0) return px / 2;
        return static_cast<int>(face->face->glyph->advance.x >> 6);
    }

    int textWidth(const std::string& text, int px) {
        int width = 0;
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = 0;
            const ssize_t unit = decode_utf8(&cp, reinterpret_cast<const uint8_t*>(&text[i]));
            if (unit <= 0) break;
            i += static_cast<size_t>(unit);
            if (cp == '\n' || cp == '\r') break;
            width += glyphAdvance(cp < 0x20 || cp == 0x7f ? ' ' : cp, px);
        }
        return width;
    }

    std::vector<std::string> splitLines(const std::string& text) {
        std::vector<std::string> lines;
        size_t start = 0;
        while (start <= text.size()) {
            size_t next = text.find('\n', start);
            std::string line = text.substr(start, next == std::string::npos ? std::string::npos : next - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
            if (next == std::string::npos) break;
            start = next + 1;
        }
        return lines;
    }

    std::string fitText(const std::string& text, int px, int maxWidth) {
        if (textWidth(text, px) <= maxWidth) {
            return text;
        }

        const int ellipsis_width = textWidth("...", px);
        std::string out;
        int width = 0;
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = 0;
            const ssize_t unit = decode_utf8(&cp, reinterpret_cast<const uint8_t*>(&text[i]));
            if (unit <= 0) break;
            const std::string chunk = text.substr(i, static_cast<size_t>(unit));
            i += static_cast<size_t>(unit);
            if (cp == '\n' || cp == '\r') break;
            if (cp < 0x20 || cp == 0x7f) {
                cp = ' ';
            }
            const int adv = glyphAdvance(cp, px);
            if (width + adv > maxWidth - ellipsis_width) {
                out += "...";
                return out;
            }
            out += cp == ' ' ? " " : chunk;
            width += adv;
        }
        return out;
    }

    void drawText(int x, int y, const std::string& text, int px, u32 color) {
        int cursor_x = x;
        int cursor_y = y;
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = 0;
            const ssize_t unit = decode_utf8(&cp, reinterpret_cast<const uint8_t*>(&text[i]));
            if (unit <= 0) break;
            i += static_cast<size_t>(unit);

            if (cp == '\n') {
                cursor_x = x;
                cursor_y += px + 6;
                continue;
            }
            if (cp == '\r') {
                continue;
            }
            if (cp < 0x20 || cp == 0x7f) {
                cp = ' ';
            }

            FaceSlot* face = pickFace(cp);
            if (!face) continue;
            ensureSize(*face, px);
            const FT_UInt glyph_index = FT_Get_Char_Index(face->face, cp);
            if (glyph_index == 0) {
                cursor_x += px / 2;
                continue;
            }
            if (FT_Load_Glyph(face->face, glyph_index, FT_LOAD_DEFAULT) != 0) continue;
            if (FT_Render_Glyph(face->face->glyph, FT_RENDER_MODE_NORMAL) != 0) continue;

            const FT_GlyphSlot slot = face->face->glyph;
            const int baseline = cursor_y + px - 4;
            drawGlyph(slot->bitmap, cursor_x + slot->bitmap_left, baseline - slot->bitmap_top, color);
            cursor_x += static_cast<int>(slot->advance.x >> 6);
        }
    }

    void drawCenteredText(int center_x, int y, const std::string& text, int px, u32 color) {
        const int w = textWidth(text, px);
        drawText(center_x - w / 2, y, text, px, color);
    }

    void drawTopBar(const std::string& title, const std::string& subtitle) {
        fillRect(0, 0, kScreenWidth, 92, kPanel);
        fillRect(0, 90, kScreenWidth, 2, kAccent);
        fillRect(0, 0, kScreenWidth, 1, kBorder);
        fillRect(0, 91, kScreenWidth, 1, kBorder);

        fillRect(24, 22, 10, 48, kAccent);
        drawText(48, 22, title, 32, kText);
        if (!subtitle.empty()) {
            drawText(48, 58, fitText(subtitle, 20, 900), 20, kMuted);
        }
        drawText(650, 30, fitText("A 打开/下载  B 返回  X 刷新  Y 登录  - 下载目录  + 退出", 18, 600), 18, kMuted);
    }

    void drawBottomBar(const std::string& status) {
        fillRect(0, kScreenHeight - 44, kScreenWidth, 44, kPanel);
        fillRect(0, kScreenHeight - 45, kScreenWidth, 1, kBorder);
        drawText(24, kScreenHeight - 31, fitText(compact_line(status), 20, kScreenWidth - 48), 20, kMuted);
    }

    void drawFolderIcon(int x, int y, bool selected) {
        const u32 body = selected ? kWhite : RGBA8(229, 188, 70, 255);
        const u32 tab = selected ? RGBA8(220, 224, 231, 255) : RGBA8(247, 206, 90, 255);
        fillRect(x + 2, y + 10, 30, 20, body);
        fillRect(x, y + 6, 16, 8, tab);
        strokeRect(x + 1, y + 9, 31, 22, selected ? RGBA8(210, 216, 225, 255) : RGBA8(192, 150, 20, 255));
    }

    void drawFileIcon(int x, int y, bool selected) {
        const u32 body = selected ? kWhite : RGBA8(220, 226, 236, 255);
        const u32 fold = selected ? RGBA8(240, 244, 249, 255) : RGBA8(198, 207, 220, 255);
        fillRect(x + 3, y + 5, 24, 28, body);
        fillRect(x + 19, y + 5, 8, 8, fold);
        fillRect(x + 19, y + 5, 1, 8, kBorder);
        fillRect(x + 19, y + 12, 8, 1, kBorder);
        strokeRect(x + 3, y + 5, 24, 28, selected ? RGBA8(200, 210, 222, 255) : RGBA8(164, 176, 192, 255));
    }

    void drawListPanel(const std::vector<Crumb>& crumbs, const std::vector<FileItem>& items, int selected, int scroll) {
        const int panel_x = 24;
        const int panel_y = 112;
        const int panel_w = kScreenWidth - 48;
        const int panel_h = 560;
        fillRect(panel_x, panel_y, panel_w, panel_h, kPanel);
        strokeRect(panel_x, panel_y, panel_w, panel_h, kBorder);
        fillRect(panel_x, panel_y, 8, panel_h, kAccent);

        const std::string path = path_display(crumbs);
        drawText(panel_x + 24, panel_y + 18, fitText(path, 20, panel_w - 48), 20, kMuted);
        drawText(panel_x + 24, panel_y + 46, std::to_string(items.size()) + " 项", 18, kAccent2);

        const int list_x = panel_x + 16;
        const int list_y = panel_y + 82;
        const int row_h = 42;
        const int visible_rows = kVisibleRows;
        const int row_w = panel_w - 32;
        const int name_x = list_x + 58;
        const int size_x = list_x + row_w - 170;

        for (int row = 0; row < visible_rows; ++row) {
            const int index = scroll + row;
            const int y = list_y + row * row_h;
            if (index >= static_cast<int>(items.size())) {
                fillRect(list_x, y, row_w, row_h - 2, RGBA8(24, 29, 39, 255));
                continue;
            }

            const FileItem& item = items[static_cast<size_t>(index)];
            const bool active = index == selected;
            const u32 rowBg = active ? RGBA8(39, 92, 194, 255) : (row % 2 == 0 ? RGBA8(24, 29, 39, 255) : RGBA8(20, 25, 35, 255));
            fillRect(list_x, y, row_w, row_h - 2, rowBg);
            if (active) {
                fillRect(list_x, y, 6, row_h - 2, kAccent2);
            }

            if (item.is_dir) {
                drawFolderIcon(list_x + 14, y + 6, active);
            } else {
                drawFileIcon(list_x + 14, y + 5, active);
            }

            const u32 nameColor = active ? kWhite : kText;
            const u32 sizeColor = active ? RGBA8(236, 242, 255, 255) : kMuted;
            drawText(name_x, y + 7, fitText(item.name, 24, size_x - name_x - 20), 24, nameColor);
            const std::string size = item.is_dir ? "文件夹" : human_size(item.size);
            drawText(size_x, y + 10, size, 20, sizeColor);
        }
    }
};

static std::unique_ptr<Ui> g_ui;

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    static const char* hex = "0123456789abcdef";
    for (unsigned char ch : value) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    out += "\\u00";
                    out.push_back(hex[ch >> 4]);
                    out.push_back(hex[ch & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
        }
    }
    return out;
}

namespace mini_json {

enum class Type {
    Null,
    Bool,
    Number,
    String,
    Array,
    Object,
};

struct Value {
    Type type = Type::Null;
    bool bool_value = false;
    double number_value = 0.0;
    std::string string_value;
    std::vector<Value> array_value;
    std::map<std::string, Value> object_value;

    bool is_array() const { return type == Type::Array; }
    bool is_object() const { return type == Type::Object; }

    const Value* get(const std::string& key) const {
        if (type != Type::Object) {
            return nullptr;
        }
        auto it = object_value.find(key);
        return it == object_value.end() ? nullptr : &it->second;
    }

    std::string as_string(const std::string& fallback = {}) const {
        if (type == Type::String) {
            return string_value;
        }
        return fallback;
    }

    bool as_bool(bool fallback = false) const {
        if (type == Type::Bool) {
            return bool_value;
        }
        if (type == Type::Number) {
            return number_value != 0.0;
        }
        if (type == Type::String) {
            std::string low = lower_copy(string_value);
            return low == "1" || low == "true" || low == "yes";
        }
        return fallback;
    }

    unsigned long long as_uint(unsigned long long fallback = 0) const {
        if (type == Type::Number && number_value >= 0.0) {
            return static_cast<unsigned long long>(number_value);
        }
        if (type == Type::String) {
            char* end = nullptr;
            unsigned long long value = std::strtoull(string_value.c_str(), &end, 10);
            return end && *end == '\0' ? value : fallback;
        }
        return fallback;
    }

    long long as_int(long long fallback = 0) const {
        if (type == Type::Number) {
            return static_cast<long long>(number_value);
        }
        if (type == Type::String) {
            char* end = nullptr;
            long long value = std::strtoll(string_value.c_str(), &end, 10);
            return end && *end == '\0' ? value : fallback;
        }
        return fallback;
    }
};

class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out)) {
            return false;
        }
        skip_ws();
        if (pos_ != text_.size()) {
            set_error("Trailing data after JSON value");
            return false;
        }
        return true;
    }

    const std::string& error() const { return error_; }

private:
    const std::string& text_;
    size_t pos_ = 0;
    std::string error_;

    void set_error(const char* message) {
        if (!error_.empty()) {
            return;
        }
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "%s at byte %zu", message, pos_);
        error_ = buffer;
    }

    void skip_ws() {
        while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }

    bool consume(char expected) {
        if (pos_ < text_.size() && text_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_value(Value& out) {
        skip_ws();
        if (pos_ >= text_.size()) {
            set_error("Unexpected end of JSON");
            return false;
        }

        char ch = text_[pos_];
        if (ch == '{') {
            return parse_object(out);
        }
        if (ch == '[') {
            return parse_array(out);
        }
        if (ch == '"') {
            out.type = Type::String;
            return parse_string(out.string_value);
        }
        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            return parse_number(out);
        }
        if (match_literal("true")) {
            out.type = Type::Bool;
            out.bool_value = true;
            return true;
        }
        if (match_literal("false")) {
            out.type = Type::Bool;
            out.bool_value = false;
            return true;
        }
        if (match_literal("null")) {
            out.type = Type::Null;
            return true;
        }

        set_error("Unexpected token");
        return false;
    }

    bool match_literal(const char* literal) {
        const size_t len = std::strlen(literal);
        if (text_.compare(pos_, len, literal) == 0) {
            pos_ += len;
            return true;
        }
        return false;
    }

    bool parse_object(Value& out) {
        if (!consume('{')) {
            set_error("Expected object");
            return false;
        }
        out = Value {};
        out.type = Type::Object;

        skip_ws();
        if (consume('}')) {
            return true;
        }

        while (pos_ < text_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) {
                return false;
            }
            skip_ws();
            if (!consume(':')) {
                set_error("Expected ':' after object key");
                return false;
            }
            Value value;
            if (!parse_value(value)) {
                return false;
            }
            out.object_value[key] = value;
            skip_ws();
            if (consume('}')) {
                return true;
            }
            if (!consume(',')) {
                set_error("Expected ',' or '}' in object");
                return false;
            }
        }

        set_error("Unclosed object");
        return false;
    }

    bool parse_array(Value& out) {
        if (!consume('[')) {
            set_error("Expected array");
            return false;
        }
        out = Value {};
        out.type = Type::Array;

        skip_ws();
        if (consume(']')) {
            return true;
        }

        while (pos_ < text_.size()) {
            Value value;
            if (!parse_value(value)) {
                return false;
            }
            out.array_value.push_back(value);
            skip_ws();
            if (consume(']')) {
                return true;
            }
            if (!consume(',')) {
                set_error("Expected ',' or ']' in array");
                return false;
            }
        }

        set_error("Unclosed array");
        return false;
    }

    static bool is_hex(char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    }

    static unsigned hex_value(char ch) {
        if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
        return static_cast<unsigned>(ch - 'A' + 10);
    }

    bool parse_hex4(unsigned& value) {
        if (pos_ + 4 > text_.size()) {
            set_error("Short unicode escape");
            return false;
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            char ch = text_[pos_ + i];
            if (!is_hex(ch)) {
                set_error("Invalid unicode escape");
                return false;
            }
            value = (value << 4) | hex_value(ch);
        }
        pos_ += 4;
        return true;
    }

    static void append_utf8(std::string& out, unsigned codepoint) {
        if (codepoint <= 0x7F) {
            out.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else if (codepoint <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) {
            set_error("Expected string");
            return false;
        }
        out.clear();

        while (pos_ < text_.size()) {
            unsigned char ch = static_cast<unsigned char>(text_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20) {
                set_error("Control character in string");
                return false;
            }
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                continue;
            }

            if (pos_ >= text_.size()) {
                set_error("Unclosed escape");
                return false;
            }

            char esc = text_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    unsigned code = 0;
                    if (!parse_hex4(code)) {
                        return false;
                    }
                    if (code >= 0xD800 && code <= 0xDBFF) {
                        size_t saved = pos_;
                        if (pos_ + 2 <= text_.size() && text_[pos_] == '\\' && text_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            unsigned low = 0;
                            if (!parse_hex4(low)) {
                                return false;
                            }
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                code = 0x10000 + (((code - 0xD800) << 10) | (low - 0xDC00));
                            } else {
                                pos_ = saved;
                            }
                        }
                    }
                    append_utf8(out, code);
                    break;
                }
                default:
                    set_error("Invalid string escape");
                    return false;
            }
        }

        set_error("Unclosed string");
        return false;
    }

    bool parse_number(Value& out) {
        const char* start = text_.c_str() + pos_;
        char* end = nullptr;
        double number = std::strtod(start, &end);
        if (end == start) {
            set_error("Invalid number");
            return false;
        }
        pos_ += static_cast<size_t>(end - start);
        out = Value {};
        out.type = Type::Number;
        out.number_value = number;
        return true;
    }
};

bool parse(const std::string& text, Value& out, std::string& error) {
    Parser parser(text);
    if (!parser.parse(out)) {
        error = parser.error();
        return false;
    }
    return true;
}

}  // namespace mini_json

bool find_string_key(const mini_json::Value& value, const std::string& key, std::string& out) {
    if (value.type == mini_json::Type::Object) {
        const mini_json::Value* direct = value.get(key);
        if (direct && direct->type == mini_json::Type::String) {
            out = direct->string_value;
            return true;
        }
        for (const auto& pair : value.object_value) {
            if (find_string_key(pair.second, key, out)) {
                return true;
            }
        }
    } else if (value.type == mini_json::Type::Array) {
        for (const auto& item : value.array_value) {
            if (find_string_key(item, key, out)) {
                return true;
            }
        }
    }
    return false;
}

std::string response_message(const mini_json::Value& root) {
    std::string message;
    if (find_string_key(root, "message", message) || find_string_key(root, "msg", message) ||
        find_string_key(root, "error", message)) {
        return message;
    }
    const mini_json::Value* status = root.get("status");
    if (status) {
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "status=%lld", status->as_int());
        return buffer;
    }
    return "Unknown API response";
}

struct HttpResult {
    long status = 0;
    std::string body;
    std::string error;
};

size_t write_string_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* body = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    body->append(ptr, total);
    return total;
}

size_t write_file_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    FILE* file = static_cast<FILE*>(userdata);
    const size_t total = size * nmemb;
    return std::fwrite(ptr, 1, total, file);
}

struct DownloadProgress {
    PadState* pad = nullptr;
    std::string name;
    unsigned long long last_drawn = 0;
    unsigned long long expected_total = 0;
    bool cancelled = false;
};

void draw_download_progress(const DownloadProgress& progress, curl_off_t now, curl_off_t total) {
    if (g_ui) {
        g_ui->drawDownloadProgress(progress.name, static_cast<unsigned long long>(now),
                                   static_cast<unsigned long long>(total), progress.cancelled);
    }
}

int progress_cb(void* userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* progress = static_cast<DownloadProgress*>(userdata);
    if (progress->pad) {
        padUpdate(progress->pad);
        if (padGetButtonsDown(progress->pad) & HidNpadButton_B) {
            progress->cancelled = true;
            return 1;
        }
    }

    const unsigned long long now = static_cast<unsigned long long>(std::max<curl_off_t>(dlnow, 0));
    const unsigned long long total = dltotal > 0
        ? static_cast<unsigned long long>(dltotal)
        : progress->expected_total;
    if ((total > 0 && now >= total) || now >= progress->last_drawn + 128ULL * 1024ULL) {
        progress->last_drawn = now;
        draw_download_progress(*progress, static_cast<curl_off_t>(now), static_cast<curl_off_t>(total));
    }
    return 0;
}

std::string curl_url_encode(const std::string& value) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        return value;
    }
    char* escaped = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    std::string out = escaped ? escaped : value;
    if (escaped) {
        curl_free(escaped);
    }
    curl_easy_cleanup(curl);
    return out;
}

std::string make_request_id() {
    static bool seeded = false;
    if (!seeded) {
        std::srand(static_cast<unsigned>(std::time(nullptr) ^ armGetSystemTick()));
        seeded = true;
    }

    const unsigned a = static_cast<unsigned>(std::rand());
    const unsigned b = static_cast<unsigned>(std::rand());
    const unsigned c = static_cast<unsigned>(std::rand());
    const unsigned d = static_cast<unsigned>(std::rand());
    const unsigned long long e = (static_cast<unsigned long long>(armGetSystemTick()) << 16) ^
                                 static_cast<unsigned long long>(std::rand());

    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%08x-%04x-%04x-%04x-%012llx",
                  a, b & 0xffff, (c & 0x0fff) | 0x4000, (d & 0x3fff) | 0x8000,
                  e & 0xffffffffffffULL);
    return buffer;
}

std::string build_quark_qr_url(const std::string& token) {
    return "https://su.quark.cn/4_eMHBJ?token=" + curl_url_encode(token) +
           "&client_id=532&ssb=weblogin&uc_param_str=&uc_biz_str="
           "S%3Acustom%7COPT%3ASAREA%400%7COPT%3AIMMERSIVE%401%7COPT%3ABACK_BTN_STYLE%400";
}

std::vector<std::string> qr_lines_for_url(const std::string& url) {
    std::vector<std::string> lines;
    try {
        const qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(url.c_str(), qrcodegen::QrCode::Ecc::LOW);
        const int size = qr.getSize();
        const int border = 2;

        for (int y = -border; y < size + border; y += 2) {
            std::string line;
            for (int x = -border; x < size + border; ++x) {
                const bool top = qr.getModule(x, y);
                const bool bottom = qr.getModule(x, y + 1);
                if (top && bottom) {
                    line.push_back(static_cast<char>(0xdb));
                } else if (top && !bottom) {
                    line.push_back(static_cast<char>(0xdf));
                } else if (!top && bottom) {
                    line.push_back(static_cast<char>(0xdc));
                } else {
                    line += " ";
                }
            }
            lines.push_back(line);
        }
    } catch (const std::exception&) {
        lines.clear();
    }
    return lines;
}

void render_qr_login(const std::vector<std::string>& qr_lines, const std::string& qr_url,
                     const std::string& status, int remaining) {
    (void)qr_lines;
    if (g_ui) {
        g_ui->drawQrLogin(qr_url, status, remaining);
    }
}

std::string cookie_string_from_curl(CURL* curl) {
    curl_slist* cookies = nullptr;
    CURLcode info = curl_easy_getinfo(curl, CURLINFO_COOKIELIST, &cookies);
    if (info != CURLE_OK || !cookies) {
        return {};
    }

    std::vector<std::string> pairs;
    for (curl_slist* node = cookies; node; node = node->next) {
        std::string line = node->data ? node->data : "";
        std::vector<std::string> fields;
        size_t start = 0;
        while (start <= line.size()) {
            size_t tab = line.find('\t', start);
            fields.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) {
                break;
            }
            start = tab + 1;
        }
        if (fields.size() >= 7 && fields[0].find("quark.cn") != std::string::npos &&
            !fields[5].empty()) {
            pairs.push_back(fields[5] + "=" + fields[6]);
        }
    }
    curl_slist_free_all(cookies);

    std::string out;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (i > 0) {
            out += "; ";
        }
        out += pairs[i];
    }
    return out;
}

class QuarkLogin {
public:
    explicit QuarkLogin(const Config& config) : cfg_(config) {}

    bool login(PadState& pad, std::string& cookie, std::string& error) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            error = "curl_easy_init failed";
            return false;
        }
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");

        std::string token;
        std::string qr_url;
        if (!get_qr_token(curl, token, qr_url, error)) {
            curl_easy_cleanup(curl);
            return false;
        }

        const std::vector<std::string> qr_lines = qr_lines_for_url(qr_url);
        std::string status = "等待手机确认登录...";
        const time_t started = std::time(nullptr);
        time_t next_poll = 0;

        while (appletMainLoop()) {
            const int elapsed = static_cast<int>(std::time(nullptr) - started);
            const int remaining = cfg_.qr_timeout - elapsed;
            if (remaining <= 0) {
                error = "二维码登录超时。";
                curl_easy_cleanup(curl);
                return false;
            }

            render_qr_login(qr_lines, qr_url, status, remaining);
            padUpdate(&pad);
            const u64 down = padGetButtonsDown(&pad);
            if (down & HidNpadButton_B) {
                error = "已取消扫码登录。";
                curl_easy_cleanup(curl);
                return false;
            }
            if (down & HidNpadButton_Plus) {
                error = "Exit requested.";
                curl_easy_cleanup(curl);
                return false;
            }

            const time_t now = std::time(nullptr);
            if (now >= next_poll) {
                std::string service_ticket;
                LoginPoll poll = poll_login(curl, token, service_ticket, error);
                if (poll == LoginPoll::Success) {
                    status = "已确认登录，正在获取账号会话...";
                    render_qr_login(qr_lines, qr_url, status, remaining);
                    if (!fetch_cookie(curl, service_ticket, cookie, error)) {
                        curl_easy_cleanup(curl);
                        return false;
                    }
                    curl_easy_cleanup(curl);
                    return true;
                }
                if (poll == LoginPoll::Failed) {
                    curl_easy_cleanup(curl);
                    return false;
                }
                status = "等待手机确认登录...";
                next_poll = now + 2;
            }

            svcSleepThread(100'000'000);
        }

        error = "应用已关闭。";
        curl_easy_cleanup(curl);
        return false;
    }

private:
    enum class LoginPoll {
        Waiting,
        Success,
        Failed,
    };

    Config cfg_;

    curl_slist* headers(bool account_info) const {
        curl_slist* list = nullptr;
        list = curl_slist_append(list, "Accept: application/json, text/plain, */*");
        list = curl_slist_append(list, "Accept-Language: zh-CN,zh;q=0.9,en;q=0.8");
        list = curl_slist_append(list, "Cache-Control: no-cache");
        list = curl_slist_append(list, "Pragma: no-cache");
        list = curl_slist_append(list, "Referer: https://pan.quark.cn/");
        list = curl_slist_append(list,
            "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
            "(KHTML, like Gecko) Chrome/139.0.0.0 Safari/537.36");
        if (account_info) {
            list = curl_slist_append(list, "Origin: https://pan.quark.cn");
        }
        return list;
    }

    bool get(CURL* curl, const std::string& url, bool account_info, HttpResult& result) const {
        result = HttpResult {};
        curl_easy_reset(curl);
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
        curl_slist* header_list = headers(account_info);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, cfg_.tls_verify ? 1L : 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, cfg_.tls_verify ? 2L : 0L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

        CURLcode code = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
        if (code != CURLE_OK) {
            result.error = curl_easy_strerror(code);
        }
        curl_slist_free_all(header_list);
        return code == CURLE_OK;
    }

    bool parse_body(const HttpResult& http, mini_json::Value& root, std::string& error) const {
        if (http.status < 200 || http.status >= 300) {
            error = "HTTP " + std::to_string(http.status) + ": " + utf8_prefix(http.body, 160);
            return false;
        }
        std::string json_error;
        if (!mini_json::parse(http.body, root, json_error)) {
            error = "JSON parse failed: " + json_error;
            return false;
        }
        return true;
    }

    bool get_qr_token(CURL* curl, std::string& token, std::string& qr_url, std::string& error) const {
        const std::string url =
            "https://uop.quark.cn/cas/ajax/getTokenForQrcodeLogin?client_id=532&v=1.2&request_id=" +
            curl_url_encode(make_request_id());

        HttpResult http;
        if (!get(curl, url, false, http)) {
            error = http.error;
            return false;
        }

        mini_json::Value root;
        if (!parse_body(http, root, error)) {
            return false;
        }

        const mini_json::Value* status = root.get("status");
        const mini_json::Value* data = root.get("data");
        const mini_json::Value* members = data ? data->get("members") : nullptr;
        const mini_json::Value* token_value = members ? members->get("token") : nullptr;
        if (!status || status->as_int() != 2000000 || !token_value || token_value->as_string().empty()) {
            error = "获取二维码失败：" + response_message(root);
            return false;
        }

        token = token_value->as_string();
        qr_url = build_quark_qr_url(token);
        return true;
    }

    LoginPoll poll_login(CURL* curl, const std::string& token, std::string& service_ticket,
                         std::string& error) const {
        const std::string url =
            "https://uop.quark.cn/cas/ajax/getServiceTicketByQrcodeToken?client_id=532&v=1.2&token=" +
            curl_url_encode(token) + "&request_id=" + curl_url_encode(make_request_id());

        HttpResult http;
        if (!get(curl, url, false, http)) {
            error = http.error;
            return LoginPoll::Failed;
        }

        mini_json::Value root;
        if (!parse_body(http, root, error)) {
            return LoginPoll::Failed;
        }

        const long long status = root.get("status") ? root.get("status")->as_int() : 0;
        const mini_json::Value* data = root.get("data");
        const mini_json::Value* members = data ? data->get("members") : nullptr;
        const mini_json::Value* ticket = members ? members->get("service_ticket") : nullptr;
        if (status == 2000000 && ticket && !ticket->as_string().empty()) {
            service_ticket = ticket->as_string();
            return LoginPoll::Success;
        }

        if (status == 50004001 || status == 0) {
            return LoginPoll::Waiting;
        }

        if (status == 50004002 || status == 50004003 || status == 50004004) {
            error = "扫码登录失败：" + response_message(root);
            return LoginPoll::Failed;
        }

        return LoginPoll::Waiting;
    }

    bool fetch_cookie(CURL* curl, const std::string& service_ticket, std::string& cookie,
                      std::string& error) const {
        const std::string url = "https://pan.quark.cn/account/info?st=" +
            curl_url_encode(service_ticket) + "&lw=scan";

        HttpResult http;
        if (!get(curl, url, true, http)) {
            error = http.error;
            return false;
        }
        if (http.status < 200 || http.status >= 300) {
            error = "Account info HTTP " + std::to_string(http.status);
            return false;
        }

        cookie = cookie_string_from_curl(curl);
        if (cookie.empty()) {
            error = "登录成功，但没有拿到 quark.cn 会话 Cookie。";
            return false;
        }
        return true;
    }
};

class QuarkClient {
public:
    explicit QuarkClient(Config config) : cfg_(config) {}

    bool list_folder(const std::string& fid, std::vector<FileItem>& out, std::string& error) {
        out.clear();
        constexpr int page_size = 100;

        for (int page = 1; page <= 50; ++page) {
            std::string url = cfg_.api_base +
                "/file/sort?pr=ucpro&fr=pc&uc_param_str=&pdir_fid=" + url_encode(fid) +
                "&_page=" + std::to_string(page) +
                "&_size=" + std::to_string(page_size) +
                "&_fetch_total=1&_fetch_sub_dirs=0&_sort=file_type%3Aasc%2Cfile_name%3Aasc";

            HttpResult http;
            if (!request("GET", url, "", http)) {
                error = http.error;
                return false;
            }
            if (http.status < 200 || http.status >= 300) {
                error = "HTTP " + std::to_string(http.status) + ": " + utf8_prefix(http.body, 160);
                return false;
            }

            mini_json::Value root;
            std::string json_error;
            if (!mini_json::parse(http.body, root, json_error)) {
                error = "JSON parse failed: " + json_error;
                return false;
            }

            const mini_json::Value* data = root.get("data");
            const mini_json::Value* list = data ? data->get("list") : nullptr;
            if (!list || !list->is_array()) {
                error = response_message(root);
                return false;
            }

            const size_t before = out.size();
            for (const auto& entry : list->array_value) {
                if (!entry.is_object()) {
                    continue;
                }
                FileItem item;
                const mini_json::Value* fid_value = entry.get("fid");
                const mini_json::Value* name_value = entry.get("file_name");
                if (!name_value) {
                    name_value = entry.get("name");
                }
                if (!fid_value || !name_value) {
                    continue;
                }
                item.fid = fid_value->as_string();
                item.name = name_value->as_string();

                const mini_json::Value* dir_value = entry.get("dir");
                const mini_json::Value* file_type = entry.get("file_type");
                const mini_json::Value* obj_category = entry.get("obj_category");
                item.is_dir = (dir_value && dir_value->as_bool(false)) ||
                              (obj_category && lower_copy(obj_category->as_string()) == "folder") ||
                              (file_type && lower_copy(file_type->as_string()) == "folder");

                const mini_json::Value* size_value = entry.get("size");
                if (!size_value) {
                    size_value = entry.get("file_size");
                }
                item.size = size_value ? size_value->as_uint(0) : 0;
                if (!item.fid.empty() && !item.name.empty()) {
                    out.push_back(item);
                }
            }

            const mini_json::Value* total_value = data ? data->get("total") : nullptr;
            const unsigned long long total = total_value ? total_value->as_uint(0) : 0;
            if (out.size() == before || list->array_value.size() < static_cast<size_t>(page_size) ||
                (total > 0 && out.size() >= total)) {
                break;
            }
        }

        std::sort(out.begin(), out.end(), [](const FileItem& a, const FileItem& b) {
            if (a.is_dir != b.is_dir) {
                return a.is_dir && !b.is_dir;
            }
            return lower_copy(a.name) < lower_copy(b.name);
        });
        return true;
    }

    bool get_download_url(const FileItem& item, std::string& download_url, std::string& error) {
        std::string url = download_api_base() + "/file/download?entry=ft&fr=pc&pr=ucpro&uc_param_str=&__t=" +
            std::to_string(static_cast<long long>(std::time(nullptr)) * 1000LL);
        std::string body = "{\"fids\":[\"" + json_escape(item.fid) + "\"]}";

        HttpResult http;
        if (!request("POST", url, body, http, kQuarkDriveUserAgent)) {
            error = http.error;
            return false;
        }
        if (http.status < 200 || http.status >= 300) {
            error = "HTTP " + std::to_string(http.status) + ": " + utf8_prefix(http.body, 160);
            return false;
        }

        mini_json::Value root;
        std::string json_error;
        if (!mini_json::parse(http.body, root, json_error)) {
            error = "JSON parse failed: " + json_error;
            return false;
        }
        if (!find_string_key(root, "download_url", download_url) || download_url.empty()) {
            error = response_message(root);
            return false;
        }
        return true;
    }

    bool download_to_file(const std::string& url, const std::string& local_path, const FileItem& item,
                          PadState& pad, std::string& error) {
        std::string part_path = local_path + ".part";
        FILE* file = std::fopen(part_path.c_str(), "wb");
        if (!file) {
            error = "无法打开输出文件：" + part_path;
            return false;
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            std::fclose(file);
            error = "curl_easy_init failed";
            return false;
        }

        DownloadProgress progress;
        progress.pad = &pad;
        progress.name = item.name;
        progress.expected_total = item.size;

        curl_slist* headers = download_headers();
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 64L * 1024L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, cfg_.tls_verify ? 1L : 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, cfg_.tls_verify ? 2L : 0L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

        draw_download_progress(progress, 0, static_cast<curl_off_t>(item.size));
        CURLcode code = curl_easy_perform(curl);
        long status = 0;
        curl_off_t downloaded = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &downloaded);
        if (downloaded > 0) {
            draw_download_progress(progress, downloaded, static_cast<curl_off_t>(item.size));
        }

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        std::fflush(file);
        std::fclose(file);

        if (progress.cancelled) {
            std::remove(part_path.c_str());
            error = "下载已取消。";
            return false;
        }
        if (code != CURLE_OK) {
            std::remove(part_path.c_str());
            error = curl_easy_strerror(code);
            return false;
        }
        if (status < 200 || status >= 300) {
            std::string body = read_file_text(part_path.c_str());
            std::remove(part_path.c_str());
            error = "下载 HTTP " + std::to_string(status);
            if (!body.empty()) {
                error += ": " + summarize_http_body(body);
            }
            return false;
        }
        struct stat saved_stat {};
        if (item.size > 0 && stat(part_path.c_str(), &saved_stat) == 0 &&
            static_cast<unsigned long long>(saved_stat.st_size) < item.size) {
            std::remove(part_path.c_str());
            error = "下载不完整：已保存 " + human_size(static_cast<unsigned long long>(saved_stat.st_size)) +
                " / " + human_size(item.size);
            return false;
        }
        std::remove(local_path.c_str());
        if (std::rename(part_path.c_str(), local_path.c_str()) != 0) {
            std::remove(part_path.c_str());
            error = "无法完成文件保存：" + local_path;
            return false;
        }
        return true;
    }

private:
    Config cfg_;

    std::string url_encode(const std::string& value) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            return value;
        }
        char* escaped = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
        std::string out = escaped ? escaped : value;
        if (escaped) {
            curl_free(escaped);
        }
        curl_easy_cleanup(curl);
        return out;
    }

    curl_slist* common_headers(bool json_body, const char* user_agent_value = kBrowserUserAgent) const {
        curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Accept: application/json, text/plain, */*");
        headers = curl_slist_append(headers, "Accept-Language: zh-CN,zh;q=0.9,en;q=0.8");
        headers = curl_slist_append(headers, "Origin: https://pan.quark.cn");
        headers = curl_slist_append(headers, "Referer: https://pan.quark.cn/");
        std::string user_agent = std::string("User-Agent: ") + user_agent_value;
        headers = curl_slist_append(headers, user_agent.c_str());
        if (json_body) {
            headers = curl_slist_append(headers, "Content-Type: application/json;charset=UTF-8");
        }
        return headers;
    }

    curl_slist* download_headers() const {
        curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Accept: */*");
        headers = curl_slist_append(headers, "Accept-Language: zh-CN,zh;q=0.9,en;q=0.8");
        headers = curl_slist_append(headers, "Cache-Control: no-cache");
        headers = curl_slist_append(headers, "Pragma: no-cache");
        headers = curl_slist_append(headers, "Referer: https://pan.quark.cn/");
        std::string cookie_header = "Cookie: " + cfg_.cookie;
        headers = curl_slist_append(headers, cookie_header.c_str());
        std::string user_agent = std::string("User-Agent: ") + kQuarkDriveUserAgent;
        headers = curl_slist_append(headers, user_agent.c_str());
        return headers;
    }

    void apply_quark_cookies(CURL* curl) const {
        size_t start = 0;
        while (start < cfg_.cookie.size()) {
            size_t end = cfg_.cookie.find(';', start);
            std::string pair = trim(cfg_.cookie.substr(
                start, end == std::string::npos ? std::string::npos : end - start));
            if (!pair.empty() && pair.find('=') != std::string::npos) {
                std::string set_cookie = "Set-Cookie: " + pair + "; Domain=.quark.cn; Path=/";
                curl_easy_setopt(curl, CURLOPT_COOKIELIST, set_cookie.c_str());
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    }

    std::string download_api_base() const {
        std::string base = cfg_.api_base;
        const std::string old_host = "https://drive-pc.quark.cn";
        if (base.compare(0, old_host.size(), old_host) == 0) {
            base.replace(0, old_host.size(), "https://drive.quark.cn");
        }
        return base;
    }

    bool request(const char* method, const std::string& url, const std::string& body,
                 HttpResult& result, const char* user_agent_value = kBrowserUserAgent) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            result.error = "curl_easy_init failed";
            return false;
        }

        const bool is_post = std::strcmp(method, "POST") == 0;
        curl_slist* headers = common_headers(is_post, user_agent_value);

        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
        apply_quark_cookies(curl);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, cfg_.tls_verify ? 1L : 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, cfg_.tls_verify ? 2L : 0L);
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

        if (is_post) {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        }

        CURLcode code = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
        if (code != CURLE_OK) {
            result.error = curl_easy_strerror(code);
        }
        std::string updated_cookie = cookie_string_from_curl(curl);
        if (!updated_cookie.empty()) {
            cfg_.cookie = updated_cookie;
        }

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return code == CURLE_OK;
    }
};

void render_browser(const std::vector<Crumb>& crumbs, const std::vector<FileItem>& items,
                    int selected, int scroll, const std::string& status) {
    if (g_ui) {
        g_ui->drawBrowser(crumbs, items, selected, scroll, status);
    }
}

void render_message(const std::string& title, const std::string& message) {
    if (g_ui) {
        g_ui->drawMessage(title, message);
    }
}

std::string normalize_download_dir(std::string path) {
    path = trim(path);
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.empty()) {
        return kDefaultDownloadDir;
    }
    while (path.size() > std::strlen("sdmc:/") && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

bool edit_download_dir(Config& cfg, std::string& status) {
    SwkbdConfig keyboard {};
    Result rc = swkbdCreate(&keyboard, 0);
    if (R_FAILED(rc)) {
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), "无法打开输入键盘：0x%x", rc);
        status = buffer;
        return false;
    }

    swkbdConfigMakePresetDefault(&keyboard);
    swkbdConfigSetType(&keyboard, SwkbdType_QWERTY);
    swkbdConfigSetHeaderText(&keyboard, "设置下载目录");
    swkbdConfigSetSubText(&keyboard, "请输入 SD 卡路径，例如 sdmc:/quark-drive/downloads");
    swkbdConfigSetGuideText(&keyboard, "sdmc:/quark-drive/downloads");
    swkbdConfigSetOkButtonText(&keyboard, "保存");
    swkbdConfigSetInitialText(&keyboard, cfg.download_dir.c_str());
    swkbdConfigSetStringLenMax(&keyboard, 240);
    swkbdConfigSetStringLenMin(&keyboard, 6);
    swkbdConfigSetInitialCursorPos(&keyboard, 1);
    swkbdConfigSetReturnButtonFlag(&keyboard, 0);
    swkbdConfigSetBlurBackground(&keyboard, 1);

    char output[512] {};
    rc = swkbdShow(&keyboard, output, sizeof(output));
    swkbdClose(&keyboard);

    if (R_FAILED(rc)) {
        status = "已取消设置下载目录";
        return false;
    }

    std::string new_dir = normalize_download_dir(output);
    if (new_dir.compare(0, std::strlen("sdmc:/"), "sdmc:/") != 0) {
        status = "下载目录必须以 sdmc:/ 开头";
        return false;
    }

    if (!make_dir_recursive(new_dir)) {
        status = "无法创建下载目录：" + new_dir;
        return false;
    }

    cfg.download_dir = new_dir;
    std::string save_error;
    if (!save_config(cfg, save_error)) {
        status = "保存配置失败：" + save_error;
        return false;
    }

    status = "下载目录已设置为：" + cfg.download_dir;
    return true;
}

}  // namespace

int main(int, char**) {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    g_ui = std::make_unique<Ui>();
    if (!g_ui->init()) {
        g_ui.reset();
        return 1;
    }

    render_message("夸克网盘", "正在初始化网络...");

    write_default_config_if_missing();

    Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "socketInitializeDefault failed: 0x%x", rc);
        render_message("网络错误", msg);
        wait_for_exit(pad);
        g_ui.reset();
        return 1;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    Config cfg;
    std::string error;
    if (!load_config(cfg, error)) {
        render_message("需要配置",
            error + "\n\n请编辑 " + std::string(kConfigPath) + "，或保持 cookie= 为空后扫码登录。");
        wait_for_exit(pad);
        curl_global_cleanup();
        socketExit();
        g_ui.reset();
        return 1;
    }

    make_dir_recursive(cfg.download_dir);

    auto run_qr_login = [&](const std::string& reason) -> bool {
        QuarkLogin login(cfg);
        std::string new_cookie;
        std::string login_error;
        render_message("扫码登录", reason);
        svcSleepThread(500'000'000);
        if (!login.login(pad, new_cookie, login_error)) {
            if (login_error.find("resolve host") != std::string::npos ||
                login_error.find("Couldn't resolve") != std::string::npos) {
                login_error +=
                    "\n\nDNS 解析失败。请在 Ryujinx 开启 Guest Internet Access，重启模拟器，"
                    "并允许 Ryujinx 通过 Windows 防火墙。";
            }
            render_message("扫码登录失败", login_error);
            wait_for_exit(pad);
            return false;
        }

        cfg.cookie = new_cookie;
        std::string save_error;
        if (!save_config(cfg, save_error)) {
            render_message("扫码登录提示", "登录成功，但保存配置失败：\n" + save_error);
            wait_for_exit(pad);
            return false;
        }
        return true;
    };

    if (cfg.cookie.empty()) {
        if (!run_qr_login("cookie= 为空，请用手机夸克 App 扫码登录。")) {
            curl_global_cleanup();
            socketExit();
            g_ui.reset();
            return 1;
        }
    }

    QuarkClient client(cfg);
    std::vector<Crumb> crumbs;
    crumbs.push_back({cfg.root_fid, "根目录"});
    std::vector<FileItem> items;
    int selected = 0;
    int scroll = 0;
    std::string status = "正在加载...";

    auto clamp_selection = [&]() {
        if (items.empty()) {
            selected = 0;
            scroll = 0;
            return;
        }
        if (selected < 0) {
            selected = 0;
        }
        if (selected >= static_cast<int>(items.size())) {
            selected = static_cast<int>(items.size()) - 1;
        }
        if (selected < scroll) {
            scroll = selected;
        }
        if (selected >= scroll + kVisibleRows) {
            scroll = selected - kVisibleRows + 1;
        }
        if (scroll < 0) {
            scroll = 0;
        }
    };

    auto refresh = [&]() {
        render_browser(crumbs, items, selected, scroll, "正在加载...");
        std::vector<FileItem> loaded;
        std::string list_error;
        if (client.list_folder(crumbs.back().fid, loaded, list_error)) {
            items = loaded;
            status.clear();
            clamp_selection();
        } else {
            status = "加载失败：" + list_error;
        }
    };

    refresh();

    while (appletMainLoop()) {
        clamp_selection();
        render_browser(crumbs, items, selected, scroll, status);

        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        const u64 held = padGetButtons(&pad);

        if (down & HidNpadButton_Plus) {
            break;
        }
        if ((down & HidNpadButton_X) != 0) {
            refresh();
        } else if ((down & HidNpadButton_Y) != 0) {
            if (run_qr_login("正在启动扫码登录，请用手机夸克 App 扫码。")) {
                client = QuarkClient(cfg);
                selected = 0;
                scroll = 0;
                refresh();
            }
        } else if ((down & HidNpadButton_Minus) != 0) {
            std::string dir_status;
            render_message("设置下载目录", "正在打开输入键盘...");
            edit_download_dir(cfg, dir_status);
            status = dir_status;
        } else if ((down & HidNpadButton_B) != 0) {
            if (crumbs.size() > 1) {
                crumbs.pop_back();
                selected = 0;
                scroll = 0;
                refresh();
            } else {
                status = "已经在根目录。";
            }
        } else if ((down & HidNpadButton_A) != 0 && !items.empty()) {
            const FileItem& item = items[static_cast<size_t>(selected)];
            if (item.is_dir) {
                crumbs.push_back({item.fid, item.name});
                selected = 0;
                scroll = 0;
                refresh();
            } else {
                std::string download_url;
                status = "正在准备下载...";
                render_browser(crumbs, items, selected, scroll, status);
                std::string dl_error;
                if (!client.get_download_url(item, download_url, dl_error)) {
                    status = "获取下载链接失败：" + dl_error;
                } else {
                    make_dir_recursive(cfg.download_dir);
                    std::string target = unique_path(cfg.download_dir, item.name);
                    if (client.download_to_file(download_url, target, item, pad, dl_error)) {
                        status = "已保存：" + target;
                    } else {
                        std::string detail = "文件：" + item.name + "\n目标：" + target + "\n错误：" + dl_error + "\n";
                        make_dir_recursive(kConfigDir);
                        write_file_text(kLastErrorPath, detail);
                        status = utf8_prefix(compact_line("下载失败：" + dl_error), 150) +
                            "  详情：" + std::string(kLastErrorPath);
                    }
                }
            }
        } else if ((down & HidNpadButton_Down) != 0 || (held & HidNpadButton_StickLDown) != 0) {
            if (!items.empty()) {
                ++selected;
                clamp_selection();
            }
        } else if ((down & HidNpadButton_Up) != 0 || (held & HidNpadButton_StickLUp) != 0) {
            if (!items.empty()) {
                --selected;
                clamp_selection();
            }
        } else if ((down & HidNpadButton_Right) != 0) {
            selected += kVisibleRows;
            clamp_selection();
        } else if ((down & HidNpadButton_Left) != 0) {
            selected -= kVisibleRows;
            clamp_selection();
        }

        svcSleepThread(80'000'000);
    }

    curl_global_cleanup();
    socketExit();
    g_ui.reset();
    return 0;
}
