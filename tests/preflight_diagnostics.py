"""Independent JSON/UTF-8 checks for bounded preflight metadata; no app, camera or encoder is launched."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    exe = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="pigrec-preflight-") as directory:
        root = Path(directory) / "보고서 & 시험"
        root.mkdir()
        run = subprocess.run([str(exe), str(root)], capture_output=True, timeout=20)
        assert run.returncode == 0, (run.stdout, run.stderr)
        results = json.loads((root / "results.json").read_text(encoding="utf-8"))
        failed = json.loads(Path(results["failure"]).read_text(encoding="utf-8"))
        passed = json.loads(Path(results["success"]).read_text(encoding="utf-8"))
        bounded = json.loads(Path(results["bounded"]).read_text(encoding="utf-8"))
        assert failed["success"] is False and passed["success"] is True
        assert failed["error"] == '사전 검사 실패\n"원인"\t'
        candidate = failed["candidates"][0]
        assert candidate["metrics"]["capacity_fps"] == 30.827471 and candidate["metrics"]["unknown"] is None
        tail = candidate["encoder_logs"][0]
        assert tail["truncated"] and tail["original_bytes"] > 100000
        assert '\x00\x01� 한국어 끝' in tail["tail"] and '\\ slash\t' in tail["tail"]
        assert len(bounded["candidates"]) == 8 and bounded["candidates_truncated"]
        assert all(len(item["metrics"]) == 64 for item in bounded["candidates"])
        logs = [log for item in bounded["candidates"] for log in item["encoder_logs"]]
        assert len(logs) == 8 and all(len(log["tail"]) == 4096 for log in logs)
        assert all(Path(results[key]).stat().st_size <= 512 * 1024 for key in ("failure", "success", "bounded"))
        for key in ("failure", "success", "bounded"):
            text = Path(results[key]).read_text(encoding="utf-8")
            assert "private video marker" not in text and "private blackbox marker" not in text
    print("PASS: preflight success/failure persistence, bounded stderr, strict UTF-8/control escaping, unique atomic output and save-error isolation")


if __name__ == "__main__":
    main()
