# Quark Drive Switch

这是一个给 Atmosphere/libnx 环境使用的 Nintendo Switch homebrew。它可以在掌机上显示夸克扫码登录二维码，登录后浏览夸克网盘目录，并把文件下载到 SD 卡。

需要先说明现实边界：夸克网盘没有面向普通用户公开、稳定的个人网盘 API。这个程序使用的是 PC 网页端和扫码登录接口，所以如果夸克修改接口字段、登录策略或风控策略，程序可能需要跟着更新。

## 已实现

- 读取 `SD:/config/quark-drive/config.ini`
- `cookie=` 为空时自动显示扫码登录二维码
- 扫码成功后自动保存 Cookie 到配置文件
- 连接夸克网盘 PC Web 接口
- 浏览根目录和子目录
- 分页读取目录内容
- 下载单个文件到 SD 卡
- 在应用内设置下载目录并保存到配置文件
- 下载进度显示
- 下载时按 B 取消
- 同名文件自动追加序号，避免覆盖

## 按键

- 方向键 / 左摇杆：移动选择
- A：进入文件夹，或下载选中的文件
- B：返回上级目录
- X：刷新当前目录
- Y：重新扫码登录
- `-`：设置下载目录
- `+`：退出

## SD 卡放置方式

把示例目录里的内容放到 SD 卡根目录：

```text
sdcard/switch/quark-drive-switch.nro -> SD:/switch/quark-drive-switch.nro
sdcard/config/quark-drive/config.ini -> SD:/config/quark-drive/config.ini
```

最终建议结构：

```text
SD:/switch/quark-drive-switch.nro
SD:/config/quark-drive/config.ini
SD:/quark-drive/downloads/
```

不要把配置目录放在 `SD:/switch/` 下面，否则相册里的 hbmenu 会把它当成一个普通条目显示出来。`SD:/switch/` 里建议只放 `.nro`。

## 扫码登录

1. 确保 Switch 已联网。
2. 保持 `SD:/config/quark-drive/config.ini` 里的 `cookie=` 为空。
3. 启动 `quark-drive-switch.nro`。
4. 用夸克 App 扫描屏幕上的二维码，并在手机上确认。
5. 成功后程序会自动保存 Cookie 并进入网盘文件列表。

如果二维码过期或 Cookie 失效，在文件列表界面按 `Y` 可以重新扫码登录。

## 电脑端接口测试

如果暂时没有 Switch，或者 Ryujinx 里出现 `Couldn't resolve host name`，可以先在电脑上验证夸克扫码登录和列目录接口：

```powershell
python tools\pc_quark_test.py
```

脚本会在 `tools/quark_login_qr.svg` 生成二维码并自动用浏览器打开。用夸克 App 扫码确认后，脚本会保存 Cookie 到示例 `sdcard/config/quark-drive/config.ini`，并列出根目录前几项。

如果只想测试但不写配置：

```powershell
python tools\pc_quark_test.py --no-write-config
```

## Ryujinx 测试提示

Ryujinx 里如果看到 `QR Login failed` / `Couldn't resolve host name`，说明模拟器里的 Switch 网络栈没有 DNS 解析成功。可以先检查：

- Ryujinx 设置里启用 `Guest Internet Access` 或类似的访客互联网访问选项。
- 保存设置后重启 Ryujinx。
- Windows 防火墙允许 Ryujinx 访问网络。
- 如果模拟器仍然失败，用上面的电脑端脚本先验证夸克接口；模拟器网络失败不一定代表真机失败。

## 手动 Cookie 备用方式

如果扫码接口失效，也可以手动填 Cookie：

1. 在电脑浏览器打开 `https://pan.quark.cn/` 并登录自己的账号。
2. 打开浏览器开发者工具。
3. 进入 Network/网络 面板，刷新页面。
4. 找到请求域名为 `drive-pc.quark.cn` 或 `pan.quark.cn` 的请求。
5. 在 Request Headers/请求头 中复制完整的 `Cookie` 值。
6. 粘贴到 `SD:/config/quark-drive/config.ini` 的 `cookie=` 后面。

注意：Cookie 相当于账号会话凭证，任何拿到这个值的人都可能访问你的网盘。不要分享配置文件。

## 配置

```ini
cookie=
qr_timeout=300
root_fid=0
download_dir=sdmc:/quark-drive/downloads
tls_verify=false
api_base=https://drive-pc.quark.cn/1/clouddrive
```

`root_fid=0` 通常是账号根目录。`qr_timeout=300` 表示扫码登录等待 300 秒。`tls_verify=false` 是为了适配 Switch homebrew 环境中 libcurl 通常没有 CA 证书包的情况；如果你自己给构建环境配置了 CA，可以改为 `true`。

## 构建

如果本机已经安装 devkitPro：

```sh
dkp-pacman -S --needed switch-curl switch-mbedtls switch-zlib switch-freetype
make
```

也可以直接用 Docker：

```sh
docker run --rm -v "${PWD}:/workspace" -w /workspace devkitpro/devkita64:latest /bin/bash -lc "dkp-pacman -S --noconfirm --needed switch-curl switch-mbedtls switch-zlib switch-freetype && make"
```

或者在有 `make` 的环境里：

```sh
make docker-build
```

输出文件是 `quark-drive-switch.nro`。

## 使用提醒

- 只用于下载你自己账号里有权访问的文件。
- FAT32 SD 卡无法保存单个大于 4 GB 的文件。
- exFAT 可以保存大文件，但写入过程中断电或死机时更容易损坏文件系统。
- 如果出现 `Load failed` 或拿不到下载链接，优先按 `Y` 重新扫码登录；如果仍失败，可能是夸克接口变更。
