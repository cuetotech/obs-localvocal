import io
import json
import os
from pathlib import Path
import queue
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import wave

import kiosk as k


VOICE = struct.pack("<h", 1000) * (k.FRAME_BYTES // 2)
SILENCE = b"\0" * k.FRAME_BYTES


class Fake:
    def __init__(self, responses):
        self.responses = iter(responses)
        self.calls = []

    def post(self, route, content_type, body, timeout):
        self.calls.append((route, content_type, body, timeout))
        value = next(self.responses)
        if isinstance(value, Exception):
            raise value
        return value


def reply(code, text, status="completed"):
    return {"status": status, "output": [{"type": "message", "role": "assistant",
             "content": [{"type": "output_text", "text": json.dumps(
                 {"source": code, "translation": text}, ensure_ascii=False)}]}]}


class AudioTests(unittest.TestCase):
    def test_silence_and_single_impulse_not_uploaded(self):
        seg = k.Segmenter(k.Settings())
        self.assertTrue(all(seg.feed(SILENCE) is None for _ in range(200)))
        self.assertIsNone(seg.feed(VOICE))
        self.assertTrue(all(seg.feed(SILENCE) is None for _ in range(200)))

    def test_endpointing_and_wav(self):
        seg = k.Segmenter(k.Settings())
        frames = [SILENCE] * 10 + [VOICE] * 25 + [SILENCE] * 25
        chunks = [data for frame in frames if (data := seg.feed(frame))]
        self.assertEqual(len(chunks), 1)
        self.assertLess(len(chunks[0]), len(frames) * k.FRAME_BYTES)
        with wave.open(io.BytesIO(k.wav_bytes(chunks[0])), "rb") as f:
            self.assertEqual((f.getnchannels(), f.getsampwidth(), f.getframerate()), (1, 2, 16000))
            self.assertEqual(f.readframes(f.getnframes()), chunks[0])

    def test_continuous_audio_bounded_no_overlap(self):
        cfg = k.Settings(max_segment_ms=1500)
        seg = k.Segmenter(cfg)
        frames = [VOICE] * 101
        chunks = [data for frame in frames if (data := seg.feed(frame))]
        self.assertEqual(len(chunks), 2)
        self.assertTrue(all(len(c) == 50 * k.FRAME_BYTES for c in chunks))
        self.assertLessEqual(sum(map(len, chunks)), len(frames) * k.FRAME_BYTES)

    def test_reset_drops_pre_outage_audio(self):
        seg = k.Segmenter(k.Settings())
        for _ in range(20):
            seg.feed(VOICE)
        seg.reset()
        self.assertTrue(all(seg.feed(SILENCE) is None for _ in range(100)))

    def test_wrong_frame_rejected(self):
        with self.assertRaises(ValueError):
            k.Segmenter(k.Settings()).feed(b"x")


class APITests(unittest.TestCase):
    def test_transcription_and_translation_both_directions(self):
        fake = Fake([
            {"text": "안녕하세요. 오늘 함께 모였습니다.", "languages": [{"code": "ko"}]},
            reply("ko", "Hello. We gathered together today."),
            {"text": "Thank you for coming.", "languages": [{"code": "en"}]},
            reply("en", "와 주셔서 감사합니다."),
        ])
        cfg = k.Settings()
        api = k.OpenAI(fake, cfg)
        context = k.SpeechContext(2)
        first = api.transcribe(VOICE, 3)
        self.assertEqual(api.translate(first, context, 3), ("ko", "Hello. We gathered together today."))
        second = api.transcribe(VOICE, 3)
        self.assertEqual(api.translate(second, context, 3), ("en", "와 주셔서 감사합니다."))
        route, ct, body, timeout = fake.calls[0]
        self.assertEqual(route, "/audio/transcriptions")
        self.assertTrue(ct.startswith("multipart/form-data; boundary="))
        for s in (b"gpt-transcribe", b'languages[]', b"\r\nko\r\n", b"\r\nen\r\n", b"RIFF"):
            self.assertIn(s, body)
        self.assertNotIn(b'name="language"', body)
        request = json.loads(fake.calls[1][2])
        self.assertFalse(request["store"])
        self.assertNotIn("tools", request)
        self.assertEqual(request["reasoning"]["effort"], "none")
        self.assertEqual(request["model"], "gpt-6-luna")
        self.assertTrue(request["text"]["format"]["strict"])
        self.assertEqual(json.loads(json.loads(fake.calls[3][2])["input"])["context"], [])

    def test_context_bounded_same_language(self):
        ctx = k.SpeechContext(3)
        ctx.remember("ko", "첫째")
        ctx.remember("ko", "둘째")
        self.assertEqual(ctx.snapshot("ko"), ["첫째", "둘째"])
        self.assertEqual(ctx.snapshot("en"), [])
        ctx.remember("ko", "가" * 500)
        self.assertEqual(ctx.snapshot("ko"), [])
        ctx.clear()
        self.assertEqual(ctx.snapshot("ko"), [])

    def test_mixed_and_uncertain(self):
        api = k.OpenAI(Fake([reply("en", "오늘 좋습니다."), reply("unknown", "")]), k.Settings())
        context = k.SpeechContext(2)
        self.assertEqual(api.translate(k.Transcript("Today is good. 감사합니다.", ("en", "ko")), context, 3),
                         ("en", "오늘 좋습니다."))
        self.assertEqual(api.translate(k.Transcript("123", ()), context, 3), ("unknown", ""))
        self.assertEqual(api.translate(k.Transcript("Bonjour.", ("fr",)), context, 3), ("unknown", ""))

    def test_malformed_refusal_incomplete_and_wrong_language(self):
        bads = [
            reply("ko", "English", "incomplete"), reply("en", "한국어"),
            reply("ko", "한국어"), reply("ko", ""),
            {"status":"completed","output":[{"type":"message","role":"assistant",
                "content":[{"type":"refusal","refusal":"no"}]}]},
            {"status":"completed","output":[{"type":"tool_call"}]},
        ]
        for bad in bads:
            api = k.OpenAI(Fake([bad]), k.Settings())
            with self.subTest(bad=bad), self.assertRaises(k.APIError):
                api.translate(k.Transcript("안녕하세요", ("ko",)), k.SpeechContext(2), 3)

    def test_no_control_markup_and_metadata_validation(self):
        self.assertEqual(k.safe_text("a\u202Eb\n\t c"), "ab c")
        with self.assertRaises(k.APIError):
            k.parse_transcription({"text": "foo", "languages": ["en"]})
        with self.assertRaises(k.APIError):
            k.safe_text("x" * 4097)

    def test_transport_memfd_hard_timeout_and_secret_stdin(self):
        def fake_run(args, **kwargs):
            self.assertNotIn("fake_key", repr(args))
            self.assertEqual(kwargs["input"], b"Authorization: Bearer fake_key\n")
            fd, = kwargs["pass_fds"]
            self.assertEqual(os.read(fd, 4), b"data")
            self.assertLessEqual(kwargs["timeout"], 3.5)
            return subprocess.CompletedProcess(args, 0, b'{"text":"ok"}\n200', b"")
        with patch("kiosk.subprocess.run", side_effect=fake_run):
            out = k.CurlTransport("fake_key").post("/responses", "application/json", b"data", 3)
        self.assertEqual(out, {"text": "ok"})

    def test_transport_configuration_errors_no_payload_leak(self):
        transport = k.CurlTransport("fake_key")
        with patch("kiosk.subprocess.run", return_value=subprocess.CompletedProcess([], 22, b"\n401", b"secret")):
            with self.assertRaises(k.APIRejected):
                transport.post("/responses", "application/json", b"{}", 3)


class PipelineTests(unittest.TestCase):
    def setUp(self):
        self.now = 100.0
        self.cfg = k.Settings(queue_depth=2)
        self.fake = Fake([])
        self.api = k.OpenAI(self.fake, self.cfg)
        self.pipe = k.Pipeline(self.cfg, self.api, clock=lambda: self.now)

    def test_drop_oldest_keep_newest(self):
        for _ in range(3):
            self.pipe.enqueue(VOICE)
        self.assertEqual(self.pipe.drops, 1)
        self.assertEqual([self.pipe.queue.get_nowait().seq for _ in range(2)], [2, 3])

    def test_expired_never_uploads(self):
        self.pipe.enqueue(VOICE)
        work = self.pipe.queue.get_nowait()
        self.now += self.cfg.max_age_s
        self.pipe.run_one(work)
        self.assertEqual(self.fake.calls, [])

    def test_source_then_translated_caption(self):
        pipeline = self.pipe
        class API:
            def transcribe(self, pcm, timeout):
                return k.Transcript("안녕하세요", ("ko",))
            def translate(self, transcript, context, timeout):
                state = pipeline.snapshot()
                assert state.source == transcript.text
                assert state.translation == ""
                return ("ko", "Hello")
        pipeline.api = API()
        pipeline.enqueue(VOICE)
        pipeline.run_one(pipeline.queue.get_nowait())
        state = pipeline.snapshot()
        self.assertEqual((state.source, state.translation, state.direction),
                         ("안녕하세요", "Hello", "한국어 → EN"))

    def test_failure_discards_old_audio_no_retry(self):
        self.pipe.api = k.OpenAI(Fake([k.APIError("failure")]), self.cfg)
        self.pipe.enqueue(VOICE)
        self.pipe.enqueue(VOICE)
        self.pipe.run_one(self.pipe.queue.get_nowait())
        self.assertTrue(self.pipe.queue.empty())
        self.assertGreater(self.pipe.allowed_at, self.now)
        self.pipe.enqueue(VOICE)
        self.assertTrue(self.pipe.queue.empty())
        self.assertEqual(self.pipe.snapshot().source, "")
        self.now += 4
        self.pipe.enqueue(VOICE)
        self.assertEqual(self.pipe.queue.get_nowait().generation, 1)

    def test_bad_key_stops_spend_until_restart(self):
        self.pipe.api = k.OpenAI(Fake([k.APIRejected("key")]), self.cfg)
        self.pipe.enqueue(VOICE)
        self.pipe.run_one(self.pipe.queue.get_nowait())
        self.now += 3600
        self.pipe.enqueue(VOICE)
        self.assertTrue(self.pipe.queue.empty())
        self.assertEqual(self.pipe.allowed_at, float("inf"))

    def test_late_response_invalidated(self):
        pipeline = self.pipe
        class API:
            def transcribe(self, pcm, timeout):
                pipeline.reset("mic disconnected")
                return k.Transcript("old", ("en",))
            def translate(self, *args):
                raise AssertionError("stale transcript translated")
        pipeline.api = API()
        pipeline.enqueue(VOICE)
        pipeline.run_one(pipeline.queue.get_nowait())
        self.assertEqual(pipeline.snapshot().status, "mic disconnected")
        self.assertEqual(pipeline.snapshot().source, "")

    def test_expiry_after_transcription_clears_stale_status(self):
        pipeline = self.pipe
        outer = self
        class API:
            def transcribe(self, pcm, timeout):
                outer.now += outer.cfg.max_age_s + 1
                return k.Transcript("stale", ("en",))
            def translate(self, *args):
                raise AssertionError("expired transcript translated")
        pipeline.api = API()
        pipeline.enqueue(VOICE)
        pipeline.run_one(pipeline.queue.get_nowait())
        self.assertIn("expired", pipeline.snapshot().status)

    def test_boot_budget_persisted_without_audio(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "audio-seconds"
            self.pipe.duration_path = path
            self.pipe.charge(1.25)
            self.assertEqual(path.read_text(), "1.25")
            newer = k.Pipeline(self.cfg, self.api, duration_path=path)
            self.assertEqual(newer.duration, 1.25)
            newer.duration = newer.cfg.max_audio_minutes_per_boot * 60 - 0.01
            newer.enqueue(VOICE)
            newer.run_one(newer.queue.get_nowait())
            self.assertTrue(newer.budget_exhausted)
            self.assertEqual(self.fake.calls, [])

    def test_visible_caption_expires(self):
        self.pipe.publish(source="안녕하세요", translation="Hello", direction="한국어 → EN")
        self.assertEqual(self.pipe.snapshot().translation, "Hello")
        self.now += 19
        self.assertEqual(self.pipe.snapshot().translation, "")
        self.assertEqual(self.pipe.snapshot().source, "")

    def test_settings_fail_closed(self):
        for kwargs in ({"queue_depth": 999}, {"rms_threshold": "450"},
                       {"translation_model": "deprecated"}, {"max_segment_ms": 1},
                       {"max_audio_minutes_per_boot": 0}, {"request_timeout_s": True}):
            with self.subTest(kwargs=kwargs), self.assertRaises(ValueError):
                k.Settings(**kwargs)


if __name__ == "__main__":
    unittest.main()
