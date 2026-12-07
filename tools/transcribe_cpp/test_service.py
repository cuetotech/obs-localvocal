import http.client
import json
import threading
import unittest

from service import Service, language_for, PIN, MAX_BYTES


class ProtocolTest(unittest.TestCase):
    def setUp(self):
        self.calls = []
        def infer(pcm, lang):
            self.calls.append((list(pcm), lang))
            return "테스트" if lang == "ko" else "test", lang
        self.server = Service(0, "a" * 64, "test-model", PIN[:7], ("ko", "en"), infer)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.thread.join(3)
        self.server.server_close()

    def post(self, pcm=b"\x01\x00\xff\x7f", **changes):
        headers = {"Content-Type": "application/octet-stream", "X-Somang-Token": "a" * 64,
            "X-Somang-Model": "test-model", "X-Somang-Language": "ko", "X-Somang-Request": "7"}
        headers.update(changes)
        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port, timeout=3)
        try:
            conn.request("POST", "/v1/somang/transcribe", pcm, headers)
            resp = conn.getresponse()
            return resp.status, json.loads(resp.read())
        finally:
            conn.close()

    def test_utf8_and_identity(self):
        status, obj = self.post()
        self.assertEqual(status, 200)
        self.assertEqual((obj["protocol"], obj["request_id"], obj["model"], obj["language"],
            obj["frames"], obj["text"]), (1, "7", "test-model", "ko", 2, "테스트"))
        self.assertEqual(self.calls[0][1], "ko")
        self.assertAlmostEqual(self.calls[0][0][1], 32767 / 32768)

    def test_english(self):
        self.assertEqual(self.post(**{"X-Somang-Language": "en"})[1]["text"], "test")

    def test_silence(self):
        self.assertEqual(self.post(b"\x00\x00" * 4)[1]["text"], "")
        self.assertFalse(self.calls)

    def test_fail_closed(self):
        for key, value, status in [("X-Somang-Token", "bad", 403),
            ("X-Somang-Model", "wrong", 409), ("X-Somang-Language", "auto", 422),
            ("X-Somang-Request", "bad", 400), ("Content-Type", "text/plain", 400)]:
            # The rejection must happen before reading any PCM. Do not queue an
            # unread body, which can turn a valid HTTP rejection into a TCP reset
            # on Windows when the server closes the socket.
            self.assertEqual(self.post(None, **{"Content-Length": "4", key: value})[0], status)
        self.assertEqual(self.post(None, **{"Content-Length": "1"})[0], 413)
        self.assertEqual(self.post(b"")[0], 413)
        self.assertEqual(self.post(None, **{"Content-Length": str(MAX_BYTES + 2)})[0], 413)
        self.assertFalse(self.calls)

    def test_locale(self):
        self.assertEqual(language_for(("ko-KR", "en-US"), "ko"), "ko-KR")
        with self.assertRaises(ValueError):
            language_for(("en-US",), "ko")


if __name__ == "__main__":
    unittest.main()
