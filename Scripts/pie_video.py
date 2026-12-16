"""PIE media archives. Keep PNGs when FFmpeg is unavailable."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess
import tempfile

import pie_ffmpeg


def executable():
    binary, _ = pie_ffmpeg.find()
    if not binary:
        raise FileNotFoundError("FFmpeg unavailable. Configure it in PIE Studio to read FFV1 archives.")
    return binary


def archive(folder, fps=30, expected=None, half_size=False):
    """Keep the original PNG layout if this machine cannot encode FFV1."""
    folder = Path(folder)
    frames = list(folder.glob("frame_*.png"))
    if not frames or (expected is not None and len(frames) != expected):
        raise ValueError(f"Expected {expected} frames, found {len(frames)} in {folder}")
    if not all((folder / f"frame_{i:05d}.png").is_file() for i in range(len(frames))):
        raise ValueError(f"Missing frame in {folder}")
    if not pie_ffmpeg.find()[0]:
        return False
    try:
        encode(folder, fps, expected, half_size)
    except (subprocess.SubprocessError, OSError, RuntimeError) as error:
        if not all(p.is_file() for p in frames):
            raise
        print(f"FFV1 unavailable, retained PNGs: {error}")
        return False
    return True


def run(*args):
    flags = (subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS) if os.name == "nt" else 0
    result = subprocess.run([executable(), "-nostdin", "-hide_banner", "-v", "error", "-xerror",
                             "-threads", "1", *map(str, args)], capture_output=True, creationflags=flags)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors="replace")[-2000:])
    return result.stdout


def hashes(*source):
    data = run(*source, "-map", "0:v:0", "-fps_mode", "passthrough", "-pix_fmt", "bgra",
               "-threads", "1", "-f", "framehash", "-hash", "sha256", "pipe:1")
    return [line.split(b",")[-1].strip() for line in data.splitlines() if line and not line.startswith(b"#")]


def pattern(folder):
    return str(folder).replace("%", "%%") + "/frame_%05d.png"


def encode(folder, fps=30, expected=None, half_size=False):
    folder = Path(folder).resolve(strict=True)
    video = folder / "frames.mkv"
    lock = folder.parent / ".encoding"
    with lock.open("x") as handle:
        handle.write(str(os.getpid()))
    try:
        frames = list(folder.glob("frame_*.png"))
        count = len(frames)
        if not count or expected is not None and count != expected:
            raise ValueError(f"Expected {expected} frames, found {count} in {folder}")
        ordered = [folder / f"frame_{i:05d}.png" for i in range(count)]
        def signature():
            return [(s.st_size, s.st_mtime_ns, s.st_ino) for s in map(Path.stat, ordered)]
        previous = signature()
        source = ["-framerate", str(fps), "-start_number", "0", "-i", pattern(folder)]
        if half_size:
            # Extra Slate screenshots are full resolution and may be one pixel short.
            source.extend(["-vf", "scale=ceil(iw/2):ceil(ih/2):flags=area", "-filter_threads", "1"])
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            target = Path(temp) / "frames.mkv"
            run(*source, "-c:v", "ffv1", "-level", "3", "-slicecrc", "1", "-g", "1",
                "-threads", "1", "-pix_fmt", "bgra", target)
            original = hashes(*source)
            if len(original) != count or original != hashes("-i", target) or signature() != previous:
                raise ValueError("Incomplete or non-identical FFV1 round trip")
            target.replace(video)
        for p in ordered:
            p.unlink()
        return count
    finally:
        lock.unlink(missing_ok=True)


def decode(folder, output, index=None):
    folder, output = Path(folder), Path(output)
    output.mkdir(exist_ok=True, parents=True)
    args = ["-i", folder / "frames.mkv", "-threads", "1", "-fps_mode", "passthrough", "-pix_fmt", "rgba"]
    if index is None:
        run(*args, "-start_number", "0", pattern(output))
    else:
        target = output / f"frame_{index:05d}.png"
        # Each frame is independently seekable (-g 1). HD previews are always 30 Hz.
        if index < 0:
            raise IndexError(index)
        run("-ss", f"{index / 30:.9f}", *args, "-frames:v", "1", "-update", "1", target)
        if not target.exists():
            raise IndexError(index)


@contextmanager
def images(folder):
    folder = Path(folder)
    if (folder / "frame_00000.png").exists() or not (folder / "frames.mkv").exists():
        yield folder
    else:
        with tempfile.TemporaryDirectory() as tmp:
            decode(folder, tmp)
            yield Path(tmp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["encode", "decode"])
    parser.add_argument("folder", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--index", type=int)
    parser.add_argument("--expected", type=int)
    parser.add_argument("--fps", type=int, default=30)
    args = parser.parse_args()
    if args.action == "encode":
        print("FFV1" if archive(args.folder, args.fps, args.expected) else "PNG")
    else:
        decode(args.folder, args.output, args.index)
