"""카메라/사용자 앱에 접근하지 않는 RAW 및 native JPEG H.264 변환 회귀 시험."""
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
ffmpeg = Path(sys.argv[2]).resolve(strict=True)
with tempfile.TemporaryDirectory(prefix="pigrec-h264-") as temporary:
    for mode in ("raw", "mjpg"):
        folder = Path(temporary) / mode
        folder.mkdir()
        subprocess.run([exe, mode, folder, ffmpeg], check=True, timeout=100)
print("PASS: final-only lossy H.264 workflows (RAW and native JPEG)")
