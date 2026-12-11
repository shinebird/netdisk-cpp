"""Exercise the file panel's legacy query encoding against a running server."""
import base64
from pathlib import Path
import struct
import zlib
from urllib.parse import quote, urlencode


def icon_url(path, large=False):
    encoded = base64.b64encode(quote(Path(path).as_posix(), safe="~!*'()").encode()).decode()
    return "/service/preview/fileIcon?path=" + encoded + ("&largeIcon=true" if large else "")


def sample_png(color, width=1400, height=700):
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data)))

    rows = (b"\x00" + color * width) * height
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def verify_icons(root, request, auth):
    def preview(target, headers=None):
        status, response, image = request(target, headers)
        assert status == 200 and response["Content-Type"] == "image/png", (target, status)
        assert int(response["Content-Length"]) == len(image)
        assert image.startswith(b"\x89PNG\r\n\x1a\n") and image[-8:-4] == b"IEND"
        width, height = struct.unpack_from(">II", image, 16)
        assert width > 0 and height > 0
        return image, (width, height)

    fixture = root / "icons"
    fixture.mkdir()
    unknown = fixture / "unassociated.unknownnetdisk"
    video = fixture / "clip.mp4"
    text = fixture / "note.txt"
    for item in (unknown, text, video):
        item.write_bytes(b"file icon")
        preview(icon_url(item))
    preview(icon_url(fixture))
    blank = {"username": "", "Token": ""}
    assert request(icon_url(text), blank)[0] in (401, 403)
    assert request(icon_url(fixture / "missing"))[0] == 404
    for bad in ("", "YQ==junk", "AA==", "JUU=", "JUZG"):
        assert request("/service/preview/fileIcon?path=" + bad)[0] == 400

    # The browser supplies the Base64 unescaped. Force an outer '+' as well.
    picture = fixture / "\u4e2d\u6587 + %#~~~.PNG"
    url = icon_url(picture)
    assert "+" in url
    picture.write_bytes(sample_png(b"\xff\x00\x00"))
    credentials = urlencode({"username": auth["username"], "token": auth["Token"]})
    _, small = preview(url + "&" + credentials, blank)
    native = base64.b64encode(quote(str(picture), safe="").encode()).decode()
    assert preview("/service/preview/fileIcon?" + urlencode({"path": native}))[1] == small
    large_image, large = preview(icon_url(picture, True))
    assert max(small) <= 256 and max(large) <= 1024
    # Hosts without a Shell thumbnail provider can return the type or embedded icon.
    if large[0] == 2 * large[1]:
        other = fixture / "green.png"
        other.write_bytes(sample_png(b"\x00\xff\x00"))
        assert preview(icon_url(other, True))[0] != large_image
        tiny = fixture / "tiny.png"
        tiny.write_bytes(sample_png(b"\xff\x00\x00", 64, 32))
        _, size = preview(icon_url(tiny, True))
        assert max(size) <= 64, size
    print(f"PASS: file icons, legacy query, authentication, errors; PNG sizes {small} / {large}", flush=True)
