import unittest
from score import chars, words, distance, stats, report, indexed


class ScoreTests(unittest.TestCase):
    def test_unicode(self):
        self.assertEqual(chars("가 나!"), chars("\u1100\u1161 나"))
        self.assertEqual(words("Hello, WORLD!"), ["hello", "world"])
        self.assertEqual(distance(list("abc"), list("adc")), 1)
        self.assertEqual(distance([], list("abc")), 3)
        self.assertEqual(stats([1, 2, 3, 4, 5])["p95_ms"], 5)
        self.assertIsNone(stats([])["p50_ms"])

    def test_pair(self):
        h = "a" * 64
        clips = indexed([
            {"id": "a", "sha256": h, "duration_ms": 1000, "category": "scripture",
             "language": "en", "reference": "grace and truth", "terms": ["grace"],
             "reference_utterances": 1},
            {"id": "b", "sha256": h, "duration_ms": 60000, "category": "music",
             "language": "ko", "reference": ""},
        ])
        runs = indexed([
            {"id": "a", "audio_sha256": h, "duration_ms": 1000, "status": "ok",
             "finals": [{"text": "Grace or truth"}], "latency": {"final_ms": 300}},
            {"id": "b", "audio_sha256": h, "duration_ms": 60000, "status": "ok",
             "finals": [{"text": "hallucination"}]},
        ])
        r = report(clips, runs)
        self.assertAlmostEqual(r["accuracy"]["en"]["error_rate"], 1 / 3)
        self.assertEqual(r["accuracy"]["en"]["term_recall"], 1)
        self.assertEqual(r["negative_controls"]["false_finals_per_minute"], 1)
        self.assertEqual(r["latency"]["final_ms"]["p50_ms"], 300)
        self.assertIsNone(r["latency"]["caption_ms"]["p50_ms"])
        with self.assertRaises(ValueError):
            report(clips, {"a": runs["a"]})
        runs["a"]["audio_sha256"] = "b" * 64
        with self.assertRaises(ValueError):
            report(clips, runs)


if __name__ == "__main__":
    unittest.main()
