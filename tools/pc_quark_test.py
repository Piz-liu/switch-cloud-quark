#!/usr/bin/env python3
import argparse
import json
import sys
import time
import uuid
import webbrowser
from http.cookiejar import CookieJar
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlencode
from urllib.request import HTTPCookieProcessor, Request, build_opener

from qrcodegen import QrCode


ROOT = Path(__file__).resolve().parents[1]
CONFIG_PATH = ROOT / "sdcard" / "config" / "quark-drive" / "config.ini"
QR_PATH = ROOT / "tools" / "quark_login_qr.svg"

UA = (
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/139.0.0.0 Safari/537.36"
)


def request_json(opener, url, cookie_header=None):
    headers = {
        "Accept": "application/json, text/plain, */*",
        "Accept-Language": "zh-CN,zh;q=0.9,en;q=0.8",
        "Cache-Control": "no-cache",
        "Pragma": "no-cache",
        "Referer": "https://pan.quark.cn/",
        "User-Agent": UA,
    }
    if cookie_header:
        headers["Cookie"] = cookie_header

    req = Request(url, headers=headers)
    try:
        with opener.open(req, timeout=30) as resp:
            body = resp.read().decode("utf-8", errors="replace")
            return json.loads(body)
    except HTTPError as exc:
        body = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"HTTP {exc.code}: {body[:200]}") from exc
    except URLError as exc:
        raise RuntimeError(f"Network error: {exc.reason}") from exc


def make_qr_svg(text):
    qr = QrCode.encode_text(text, QrCode.Ecc.LOW)
    border = 4
    scale = 8
    size = qr.get_size()
    dim = (size + border * 2) * scale
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {dim} {dim}" width="{dim}" height="{dim}">',
        '<rect width="100%" height="100%" fill="#fff"/>',
    ]
    for y in range(size):
        for x in range(size):
            if qr.get_module(x, y):
                parts.append(
                    f'<rect x="{(x + border) * scale}" y="{(y + border) * scale}" '
                    f'width="{scale}" height="{scale}" fill="#000"/>'
                )
    parts.append("</svg>")
    return "\n".join(parts)


def get_token(opener):
    params = {
        "client_id": "532",
        "v": "1.2",
        "request_id": str(uuid.uuid4()),
    }
    url = "https://uop.quark.cn/cas/ajax/getTokenForQrcodeLogin?" + urlencode(params)
    data = request_json(opener, url)
    token = data.get("data", {}).get("members", {}).get("token")
    if data.get("status") != 2000000 or not token:
        raise RuntimeError(f"Token request failed: {data}")
    return token


def qr_url(token):
    return (
        "https://su.quark.cn/4_eMHBJ?token="
        + quote(token)
        + "&client_id=532&ssb=weblogin&uc_param_str=&uc_biz_str="
        + "S%3Acustom%7COPT%3ASAREA%400%7COPT%3AIMMERSIVE%401%7COPT%3ABACK_BTN_STYLE%400"
    )


def poll_ticket(opener, token, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        params = {
            "client_id": "532",
            "v": "1.2",
            "token": token,
            "request_id": str(uuid.uuid4()),
        }
        url = "https://uop.quark.cn/cas/ajax/getServiceTicketByQrcodeToken?" + urlencode(params)
        data = request_json(opener, url)
        status = data.get("status")
        ticket = data.get("data", {}).get("members", {}).get("service_ticket")
        if status == 2000000 and ticket:
            return ticket
        if status in (50004002, 50004003, 50004004):
            raise RuntimeError(f"QR login failed: {data}")
        print("Waiting for scan confirmation...", flush=True)
        time.sleep(2)
    raise TimeoutError("QR login timeout")


def fetch_account_cookie(opener, jar, ticket):
    params = {"st": ticket, "lw": "scan"}
    url = "https://pan.quark.cn/account/info?" + urlencode(params)
    data = request_json(opener, url)
    pairs = []
    for cookie in jar:
        if cookie.domain and "quark.cn" in cookie.domain:
            pairs.append(f"{cookie.name}={cookie.value}")
    if not pairs:
        raise RuntimeError(f"No quark.cn cookies returned. account/info response: {data}")
    return "; ".join(pairs)


def write_cookie_to_config(cookie_string):
    if CONFIG_PATH.exists():
        lines = CONFIG_PATH.read_text(encoding="utf-8", errors="replace").splitlines()
    else:
        lines = []

    wrote = False
    out = []
    for line in lines:
        if line.startswith("cookie="):
            out.append("cookie=" + cookie_string)
            wrote = True
        else:
            out.append(line)
    if not wrote:
        out.insert(0, "cookie=" + cookie_string)

    CONFIG_PATH.parent.mkdir(parents=True, exist_ok=True)
    CONFIG_PATH.write_text("\n".join(out) + "\n", encoding="utf-8")


def list_root(opener, cookie_string):
    url = (
        "https://drive-pc.quark.cn/1/clouddrive/file/sort"
        "?pr=ucpro&fr=pc&uc_param_str=&pdir_fid=0"
        "&_page=1&_size=20&_fetch_total=1&_fetch_sub_dirs=0"
        "&_sort=file_type%3Aasc%2Cfile_name%3Aasc"
    )
    data = request_json(opener, url, cookie_header=cookie_string)
    items = data.get("data", {}).get("list", [])
    if not isinstance(items, list):
        raise RuntimeError(f"Unexpected list response: {data}")
    print("\nRoot folder sample:")
    if not items:
        print("  (empty)")
    for item in items[:20]:
        kind = "DIR " if item.get("dir") else "FILE"
        name = item.get("file_name") or item.get("name") or "(no name)"
        print(f"  {kind}  {name}")


def main():
    parser = argparse.ArgumentParser(description="PC-side Quark QR login and list test.")
    parser.add_argument("--timeout", type=int, default=300, help="QR login timeout in seconds")
    parser.add_argument("--no-open", action="store_true", help="Do not open the QR SVG in the browser")
    parser.add_argument("--no-write-config", action="store_true", help="Do not write cookie to sample config.ini")
    args = parser.parse_args()

    jar = CookieJar()
    opener = build_opener(HTTPCookieProcessor(jar))

    print("Requesting QR token...")
    token = get_token(opener)
    url = qr_url(token)
    QR_PATH.write_text(make_qr_svg(url), encoding="utf-8")
    print(f"QR saved to: {QR_PATH}")
    print("Opening QR in your browser. Scan it with the Quark app and confirm login.")
    print(f"Fallback URL: {url}")
    if not args.no_open:
        webbrowser.open(QR_PATH.as_uri())

    ticket = poll_ticket(opener, token, args.timeout)
    print("Scan confirmed. Fetching cookies...")
    cookie_string = fetch_account_cookie(opener, jar, ticket)
    print(f"Cookie count: {cookie_string.count('=')}")

    if not args.no_write_config:
        write_cookie_to_config(cookie_string)
        print(f"Wrote cookie to: {CONFIG_PATH}")

    list_root(opener, cookie_string)
    print("\nPC test passed.")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nCancelled.")
        sys.exit(130)
    except Exception as exc:
        print(f"\nERROR: {exc}", file=sys.stderr)
        sys.exit(1)
