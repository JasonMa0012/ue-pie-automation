"""Optional FFmpeg discovery and explicit per-user installation for PIE Studio."""
import argparse
import hashlib
import http.client
import itertools
from concurrent.futures import ThreadPoolExecutor, wait, FIRST_COMPLETED
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import urllib.request
import zipfile

VERSION = "9.1"
SHA256 = "b9bbbb3acece000cbeec994f856649354e52c773807841e78908374b24d658fd"
PACKAGE = f"ffmpeg-{VERSION}-essentials_build"
URLS = (f"https://www.gyan.dev/ffmpeg/builds/packages/{PACKAGE}.zip",
        f"https://github.com/GyanD/codexffmpeg/releases/download/{VERSION}/{PACKAGE}.zip")
HOME = Path(os.getenv("LOCALAPPDATA") or Path.home()) / "PIEStudio"
FLAGS = (subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS) if os.name == "nt" else 0
_verified = {}


def candidates():
    config = HOME / "ffmpeg-path.txt"
    try:
        yield config.read_text(encoding="utf-8").strip()
    except (OSError, UnicodeError):
        pass
    yield os.getenv("PIE_FFMPEG")
    # Never run an executable from the project working directory implicitly.
    for directory in os.get_exec_path():
        if os.path.isabs(directory):
            yield Path(directory) / ("ffmpeg.exe" if os.name == "nt" else "ffmpeg")
    yield HOME / "ffmpeg.exe"
    yield HOME / VERSION / "ffmpeg.exe"
    yield from (HOME / "codec/imageio_ffmpeg/binaries").glob("ffmpeg-*.exe")


def verify(binary):
    path = Path(binary).resolve(strict=True)
    stat = path.stat()
    key = (path, stat.st_mtime_ns, stat.st_size)
    if key in _verified:
        return _verified[key]

    def run(*args, data=b""):
        return subprocess.run([str(path), "-nostdin", "-v", "error", "-threads", "1", *args],
                              input=data, capture_output=True, check=True, timeout=15, creationflags=FLAGS).stdout

    version = run("-version").decode(errors="replace").split()
    if len(version) < 3 or version[:2] != ["ffmpeg", "version"]:
        raise ValueError("Not an FFmpeg executable")
    # Exercise the same pixel format, muxer, hash and frame timing options as the recorder.
    pixels = bytes(range(256)) * 8
    stream = run("-f", "rawvideo", "-pixel_format", "bgra", "-video_size", "16x16", "-i", "pipe:0",
                 "-threads", "1", "-c:v", "ffv1", "-level", "3", "-slicecrc", "1", "-g", "1",
                 "-pix_fmt", "bgra", "-f", "matroska", "pipe:1", data=pixels)
    hashes = run("-i", "pipe:0", "-fps_mode", "passthrough", "-pix_fmt", "bgra", "-threads", "1",
                 "-f", "framehash", "-hash", "sha256", "pipe:1", data=stream)
    if [line.split(b",")[-1].strip() for line in hashes.splitlines() if not line.startswith(b"#")] != [
            hashlib.sha256(pixels[:1024]).hexdigest().encode()] * 2:
        raise ValueError("FFV1 pixel mismatch")
    _verified[key] = version[2]
    return version[2]


def find():
    for item in candidates():
        if not item or not os.path.isabs(item):
            continue
        try:
            if Path(item).is_file():
                return str(item), verify(item)
        except (OSError, ValueError, subprocess.SubprocessError):
            continue
    return "", ""


def atomic_text(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False, encoding="utf-8") as f:
        f.write(value)
    Path(f.name).replace(path)


def select(binary):
    path = Path(binary).resolve(strict=True)
    version = verify(path)
    atomic_text(HOME / "ffmpeg-path.txt", str(path))
    return str(path), version


def download(target, report):
    """Read the pinned ZIP in bounded ranges. Retry a failed range on the other mirror."""
    size = 119467219
    step = 1024 * 1024
    try:
        with urllib.request.urlopen(urllib.request.Request(URLS[1], headers={"Range": "bytes=0-0"}),
                                    timeout=12) as redirect:
            mirror = redirect.geturl()
    except (OSError, http.client.HTTPException):
        mirror = URLS[0]
    sources = (mirror, URLS[0], URLS[1])

    def read_chunk(start):
        end = min(size, start + step) - 1
        for url in sources:
            try:
                req = urllib.request.Request(url, headers={"Range": f"bytes={start}-{end}"})
                with urllib.request.urlopen(req, timeout=25) as response:
                    if response.headers.get("Content-Range") != f"bytes {start}-{end}/{size}":
                        raise ValueError("Invalid Content-Range")
                    data = response.read(end - start + 2)
                    if len(data) != end - start + 1:
                        raise ValueError("Incomplete download")
                    return start, data
            except (OSError, ValueError, http.client.HTTPException):
                if url == sources[-1]:
                    raise

    with target.open("wb") as file, ThreadPoolExecutor(max_workers=6) as pool:
        offsets = iter(range(0, size, step))
        pending = {pool.submit(read_chunk, i) for i in itertools.islice(offsets, 6)}
        received = 0
        while pending:
            done, pending = wait(pending, return_when=FIRST_COMPLETED)
            for task in done:
                position, data = task.result()
                file.seek(position)
                file.write(data)
                received += len(data)
                report(f"Downloading FFmpeg {VERSION}   {received * 100 // size}%")
                start = next(offsets, None)
                if start is not None:
                    pending.add(pool.submit(read_chunk, start))
    with target.open("rb") as file:
        if hashlib.file_digest(file, "sha256").hexdigest() != SHA256:
            raise ValueError("SHA-256 verification failed")


def install(report):
    if os.name != "nt":
        raise RuntimeError("Select an FFmpeg executable for this platform.")
    destination = HOME / VERSION / "ffmpeg.exe"
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        archive = Path(tmp) / "release.zip"
        report("Connecting to the FFmpeg download server…")
        download(archive, report)
        report("Verifying FFV1 encoding and decoding…")
        binary = Path(tmp) / "ffmpeg.exe"
        with zipfile.ZipFile(archive) as package, package.open(f"{PACKAGE}/bin/ffmpeg.exe") as source:
            with binary.open("wb") as output:
                shutil.copyfileobj(source, output)
        verify(binary)
        binary.replace(destination)
    return select(destination)


def settings(action, status, binary=None):
    def report(message, path="", version="", update=False):
        atomic_text(status, json.dumps(dict(message=message, path=path, version=version, update=update)))
    try:
        if action == "select":
            path, version = select(binary)
        else:
            path, version = find()
            if action == "update" or (action == "install" and not path):
                path, version = install(report)
        message = "PNG 序列 · 未找到可用的 FFmpeg"
        update = False
        if path:
            message = "FFV1 无损 · " + version.split("-")[0]
            if action == "check":
                match = re.match(r"^n?(\d+)\.(\d+)", version)
                update = not match or tuple(map(int, match.groups())) < tuple(map(int, VERSION.split(".")))
                message += f" · 可配置 {VERSION}" if update else " · 已满足推荐版本"
        report(message, path, version, update)
    except Exception as error:
        path, version = find()
        report(("Keeping the current FFmpeg installation" if path else "Using PNG sequences") + " · Setup failed. Please retry. " + str(error)[:120],
               path, version, bool(path and action == "update"))
        return 1
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=["status", "install", "select", "check", "update"])
    parser.add_argument("status", type=Path)
    parser.add_argument("binary", nargs="?")
    args = parser.parse_args()
    raise SystemExit(settings(args.action, args.status, args.binary))
