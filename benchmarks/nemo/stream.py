"""Paced local service replay. Stores authorized transcript data only in explicit output."""
import argparse
import asyncio
import hashlib
import json
import math
import time
import wave
from pathlib import Path
from score import read_manifest

MODEL = "somang-nemotron-3.5-q8"
RATE = 16000
FINAL = "conversation.item.input_audio_transcription.completed"
PARTIAL = "conversation.item.input_audio_transcription.delta"


async def replay(ref, path, args):
    from websockets.asyncio.client import connect
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(block)
    if digest.hexdigest() != ref["sha256"]:
        raise ValueError("audio SHA-256 mismatch")
    with wave.open(str(path), "rb") as audio:
        if (audio.getframerate(), audio.getnchannels(), audio.getsampwidth(), audio.getcomptype()) != (RATE, 1, 2, "NONE"):
            raise ValueError("require 16 kHz mono uncompressed PCM16 WAV")
        duration = round(audio.getnframes() * 1000 / RATE)
        if duration != ref["duration_ms"] or duration > 4 * 60 * 60 * 1000:
            raise ValueError("invalid duration")
        locale = {"ko": "ko-KR", "en": "en-US"}[ref.get("condition_language", ref["language"])]
        async with connect(f"ws://127.0.0.1:{args.port}/v1/audio/transcriptions/realtime",
                           proxy=None, open_timeout=5, close_timeout=2, max_size=262144,
                           max_queue=16, ping_interval=None) as ws:
            if ws.remote_address[:2] != ("127.0.0.1", args.port):
                raise ValueError("not the selected loopback service")
            created = json.loads(await asyncio.wait_for(ws.recv(), 5))
            if created.get("type") != "session.created" or created["session"]["model"] != MODEL:
                raise ValueError("unexpected server/model")
            await ws.send(json.dumps({"type": "session.update", "session": {
                "sample_rate": RATE, "language": locale, "automatic_punctuation": True,
                "word_timestamps": True, "endpointing_ms": args.endpoint_ms}}))
            updated = json.loads(await asyncio.wait_for(ws.recv(), 5))
            if updated.get("type") != "session.updated":
                raise ValueError("session configuration rejected")

            finals, partial_times = [], []
            committed = False
            sent = 0
            previous_final = 0
            origin = time.monotonic()

            async def sender():
                nonlocal committed, sent
                count = RATE * args.chunk_ms // 1000
                while True:
                    pcm = audio.readframes(count)
                    if not pcm:
                        break
                    # Deliver each packet only once its samples would have been captured.
                    next_sent = sent + len(pcm) // 2
                    target = origin + next_sent / RATE
                    await asyncio.sleep(max(0, target - time.monotonic()))
                    if time.monotonic() - target > 2.0:
                        raise TimeoutError("replay fell behind real time")
                    sent = next_sent
                    await asyncio.wait_for(ws.send(pcm), 2)
                committed = True
                await asyncio.wait_for(ws.send('{"type":"input_audio_buffer.commit"}'), 2)

            async def receiver():
                nonlocal previous_final
                while True:
                    # Silence can legitimately produce no events for minutes.
                    # Bound completion after commit, not the live silent interval.
                    event = json.loads(await ws.recv())
                    received = round((time.monotonic() - origin) * 1000)
                    kind = event.get("type")
                    if kind == "error":
                        raise ValueError("server reported error")
                    if kind == "input_audio_buffer.committed":
                        return
                    if kind == PARTIAL and event.get("delta") and not committed:
                        partial_times.append(received)
                    if kind != FINAL:
                        continue
                    processed = event.get("audio_processed")
                    if not isinstance(processed, (int, float)) or not math.isfinite(processed):
                        raise ValueError("invalid audio_processed")
                    end = min(round(processed * 1000), round(sent * 1000 / RATE))
                    if end <= previous_final or processed * 1000 > sent * 1000 / RATE + 160:
                        continue
                    previous_final = end
                    if not isinstance(event.get("transcript"), str):
                        raise ValueError("invalid final transcript")
                    text = event["transcript"].strip()
                    if text:
                        finals.append({"text": text, "processed_ms": end, "received_ms": received,
                                       "after_commit": committed, "words": event.get("words", [])})
            tasks = [asyncio.create_task(sender()), asyncio.create_task(receiver())]
            try:
                done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                if tasks[1] in done and not committed:
                    await tasks[1]
                    raise ValueError("service committed before replay finished")
                await tasks[0]
                await asyncio.wait_for(tasks[1], 15)
            finally:
                for task in tasks:
                    if not task.done():
                        task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
            live = [x for x in finals if not x["after_commit"]]
            latency = {}
            # Single annotated utterance only; multiple/final-at-commit clips need
            # manual alignment, and actual display latency is never inferred here.
            if ref.get("reference_utterances") == 1 and len(finals) == 1 and len(live) == 1:
                if "speech_start_ms" in ref and partial_times:
                    latency["first_partial_ms"] = partial_times[0] - ref["speech_start_ms"]
                if "speech_end_ms" in ref:
                    latency["final_ms"] = live[0]["received_ms"] - ref["speech_end_ms"]
            return {"id": ref["id"], "audio_sha256": digest.hexdigest(), "duration_ms": duration,
                    "status": "ok", "finals": finals, "latency": latency,
                    "configuration": {"model": MODEL, "locale": locale,
                                      "transport_chunk_ms": args.chunk_ms, "endpoint_ms": args.endpoint_ms}}


async def run(args):
    manifest = Path(args.manifest).resolve()
    clips = read_manifest(manifest)
    with Path(args.out).open("x", encoding="utf-8") as out:
        for ref in clips.values():
            result = await replay(ref, manifest.parent / ref["wav"], args)
            out.write(json.dumps(result, ensure_ascii=False) + "\n")
            out.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("manifest")
    ap.add_argument("--out", required=True)
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--chunk-ms", type=int, choices=(80, 160, 320, 560), default=160)
    ap.add_argument("--endpoint-ms", type=int, choices=range(200, 2001, 50), default=800)
    a = ap.parse_args()
    if not 1024 <= a.port <= 65535:
        ap.error("invalid loopback port")
    asyncio.run(run(a))


if __name__ == "__main__":
    main()
