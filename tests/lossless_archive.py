# C++ 무손실 통합 시험의 raw/native JPEG 두 경로를 각각 새 임시 폴더에서 실행한다.
# FFmpeg 경로는 시험 인수로 받는다. Python은 시험 구동 도구이며 제품 실행 의존성이 아니다.

from pathlib import Path
import subprocess
import sys
import tempfile
exe=Path(sys.argv[1]).resolve(strict=True)
ffmpeg=Path(sys.argv[2]).resolve(strict=True)
with tempfile.TemporaryDirectory(prefix='pigrec-lossless-') as temporary:
    # 서로 다른 수집 경로의 산출물이 섞이지 않게 모드마다 폴더를 분리한다.
    for mode in ['raw','mjpg']:
        folder=Path(temporary)/mode;folder.mkdir()
        subprocess.run([exe,mode,folder,ffmpeg],check=True,timeout=60)
print('PASS: native JPEG and raw BGR end-to-end lossless workflows')
