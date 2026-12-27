"""Xvfb-only, real Tk rendering; fake captions and no network or microphone."""
import os
from pathlib import Path
import tempfile
from unittest.mock import patch
import tkinter as tk
import tkinter.font as font

import kiosk


def main():
    cfg = kiosk.Settings.load(Path("config.example.json"))
    assert cfg.demo_mode, "fresh installation must default to offline demo"
    real_tk = tk.Tk
    outcomes = []

    def make_root():
        root = real_tk()

        def check(index):
            try:
                assert root.overrideredirect(), "kiosk must be undecorated"
                assert root.winfo_width() == root.winfo_screenwidth()
                assert root.winfo_height() == root.winfo_screenheight()
                assert "Noto Sans CJK KR" in font.families()
                labels = [widget.cget("text") for widget in root.winfo_children()
                          if isinstance(widget, tk.Label)]
                assert any("No microphone or API calls" in label for label in labels)
                if index == 0:
                    assert "한국어 → EN" in labels
                    assert "Hello. We gathered together today." in labels
                    assert "안녕하세요. 오늘 함께 모였습니다." in labels
                else:
                    assert "EN → 한국어" in labels
                    assert "와 주셔서 감사합니다." in labels
                    assert "Thank you for coming." in labels
                outcomes.append(index)
            except Exception as exc:
                outcomes.append(exc)
            finally:
                if index == 1:
                    root.quit()

        root.after(1000, lambda: check(0))
        root.after(7000, lambda: check(1))
        return root

    with tempfile.TemporaryDirectory() as runtime:
        with patch.dict(os.environ, {"RUNTIME_DIRECTORY": runtime}), \
             patch.object(kiosk.Settings, "load", return_value=cfg), \
             patch.object(kiosk, "CurlTransport", side_effect=AssertionError("demo API access")), \
             patch.object(kiosk, "capture", side_effect=AssertionError("demo microphone access")), \
             patch.object(tk, "Tk", side_effect=make_root):
            kiosk.main()
        assert (Path(runtime) / "ui-heartbeat").exists()
    assert outcomes == [0, 1], outcomes
    print("Fullscreen Xvfb smoke: both bilingual demo directions, Korean font, heartbeat; no microphone/API")


if __name__ == "__main__":
    main()
