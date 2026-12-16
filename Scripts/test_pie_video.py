"""Run with Python and ffmpeg. Exercise alpha, frame order, gaps and failure preservation."""
import json
import struct
import pie_ffmpeg as setup
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch
import zlib

import pie_video as video


def png(index):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))
    header = struct.pack(">IIBBBBB", 64, 32, 8, 6, 0, 0, 0)
    pixels = b"".join(b"\0" + bytes([index, 128, y, y * 8]) * 64 for y in range(32))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b"")


class Archive(unittest.TestCase):
    def test_optional_codec(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(setup, "HOME", Path(tmp)), \
                patch.object(setup, "candidates", return_value=[]), patch.object(setup, "download") as download:
            folder = Path(tmp) / "frames"
            folder.mkdir()
            status = Path(tmp) / "status.json"
            frame = folder / "frame_00000.png"
            frame.write_bytes(png(1))
            self.assertEqual(setup.settings("status", status), 0)
            self.assertIn("PNG", json.loads(status.read_text())["message"])
            self.assertFalse(video.archive(folder, expected=1))
            with video.images(folder) as source:
                self.assertEqual((source / frame.name).read_bytes(), png(1))
            download.assert_not_called()
            with patch.object(setup, "find", return_value=("ffmpeg", "9.1")), \
                    patch.object(video, "run", side_effect=RuntimeError("encoder unavailable")):
                self.assertFalse(video.archive(folder, expected=1))
                self.assertEqual(frame.read_bytes(), png(1))
            with self.assertRaises(ValueError):
                video.archive(folder, expected=2)
            download.side_effect = OSError("offline")
            self.assertEqual(setup.settings("install", status), 1)
            self.assertFalse((setup.HOME / "ffmpeg-path.txt").exists())
            self.assertFalse((folder / "frames.mkv").exists())
            self.assertEqual(frame.read_bytes(), png(1))

    def test_select_and_reject_invalid(self):
        binary, version = setup.find()
        if not binary:
            self.skipTest("Requires an installed FFmpeg")
        with tempfile.TemporaryDirectory() as tmp, patch.object(setup, "HOME", Path(tmp)):
            status = Path(tmp) / "status.json"
            self.assertEqual(setup.settings("select", status, binary), 0)
            self.assertEqual(setup.find()[1], version)
            previous = (setup.HOME / "ffmpeg-path.txt").read_bytes()
            self.assertEqual(setup.settings("select", status, Path(tmp) / "missing.exe"), 1)
            self.assertEqual((setup.HOME / "ffmpeg-path.txt").read_bytes(), previous)
            self.assertEqual(setup.settings("check", status), 0)
            self.assertEqual(json.loads(status.read_text())["version"], version)

    def test_round_trip(self):
        if not setup.find()[0]:
            self.skipTest("Requires an installed FFmpeg")
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "test frames"
            folder.mkdir()
            for index in range(6):
                (folder / f"frame_{index:05d}.png").write_bytes(png(index))
            with self.assertRaises(ValueError):
                video.encode(folder, expected=7)
            with patch.object(video, "hashes", side_effect=[[1]*6, [2]*6]), self.assertRaises(ValueError):
                video.encode(folder)
            self.assertEqual(len(list(folder.glob("*.png"))), 6)
            self.assertEqual(video.encode(folder), 6)
            self.assertFalse(list(folder.glob("*.png")))
            with video.images(folder) as decoded:
                self.assertEqual(len(list(decoded.glob("*.png"))), 6)
                video.decode(folder, Path(tmp) / "seek", 3)
                self.assertEqual(video.hashes("-i", decoded / "frame_00003.png"),
                                 video.hashes("-i", Path(tmp) / "seek/frame_00003.png"))
            self.assertFalse(decoded.exists())
            (folder / "frames.mkv").write_bytes(b"truncated")
            with self.assertRaises(RuntimeError):
                with video.images(folder):
                    self.fail("Unexpectedly decoded invalid archive")


if __name__ == "__main__":
    unittest.main()
