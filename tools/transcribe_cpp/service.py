#!/usr/bin/env python3
"""Authenticated, bounded, loopback-only segmented ASR sidecar. No audio/text storage."""
import argparse
import array
import hashlib
import hmac
import json
import re
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

PIN = "60f6f8598257a6918ca54c8c703817e2b7ea85cf"
MANAGED_RELEASE_PIN = "af4ea6d44ebf23ab6b70b6d698b8bb50d2ec3982"
MAX_BYTES = 30 * 16000 * 2
MAX_TEXT = 8192


def language_for(languages, requested):
    if requested not in ("ko", "en"):
        raise ValueError("unsupported language")
    locale = {"ko": "ko-KR", "en": "en-US"}[requested]
    for tag in (requested, locale):
        if tag in languages:
            return tag
    raise ValueError("unsupported model language")


def valid_id(value):
    return isinstance(value, str) and re.fullmatch(r"[A-Za-z0-9_.-]{1,100}", value) is not None


class Service(HTTPServer):
    request_queue_size = 1

    def __init__(self, port, token, model_id, runtime_commit, languages, recognize):
        self.token = token
        self.model_id = model_id
        self.runtime_commit = runtime_commit
        self.languages = languages
        self.recognize = recognize
        super().__init__(("127.0.0.1", port), Handler)

    def get_request(self):
        sock, addr = super().get_request()
        sock.settimeout(2.0)
        return sock, addr


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *_args):
        pass

    def reply(self, status, data):
        body = json.dumps(data, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        try:
            if self.path != "/v1/somang/transcribe":
                self.reply(404, {"error": "path"})
                return
            if not hmac.compare_digest(self.headers.get("X-Somang-Token", ""), self.server.token):
                self.reply(403, {"error": "auth"})
                return
            if self.headers.get("X-Somang-Model") != self.server.model_id:
                self.reply(409, {"error": "model"})
                return
            req_id = self.headers.get("X-Somang-Request", "")
            language = self.headers.get("X-Somang-Language", "")
            length = self.headers.get("Content-Length", "")
            if (self.headers.get("Transfer-Encoding") is not None or
                len(self.headers.get_all("Content-Length", [])) != 1 or
                self.headers.get("Content-Type") != "application/octet-stream" or
                not re.fullmatch(r"[0-9]{1,20}", req_id) or
                not re.fullmatch(r"[0-9]{1,7}", length)):
                self.reply(400, {"error": "contract"})
                return
            size = int(length)
            if size <= 0 or size > MAX_BYTES or size % 2:
                self.reply(413, {"error": "size"})
                return
            try:
                model_language = language_for(self.server.languages, language)
            except ValueError:
                self.reply(422, {"error": "language"})
                return
            pcm = self.rfile.read(size)
            if len(pcm) != size:
                self.reply(400, {"error": "incomplete_pcm"})
                return
            samples = array.array("h")
            samples.frombytes(pcm)
            if sys.byteorder == "big":
                samples.byteswap()
            if not any(samples):
                text, detected = "", ""
            else:
                text, detected = self.server.recognize(
                    array.array("f", (s / 32768.0 for s in samples)), model_language)
            if detected and detected not in (language, model_language, {"ko": "ko-KR", "en": "en-US"}[language]):
                self.reply(422, {"error": "language_mismatch"})
                return
            text = text.strip()
            if len(text.encode("utf-8")) > MAX_TEXT or "\x00" in text:
                self.reply(422, {"error": "output_size"})
                return
            self.reply(200, {"protocol": 1, "request_id": req_id,
                "model": self.server.model_id, "runtime_commit": self.server.runtime_commit,
                "language": language, "frames": size // 2, "text": text})
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            return
        except Exception:
            # No transcript, credentials or exception bodies in logs/responses.
            try:
                self.reply(503, {"error": "inference"})
            except OSError:
                pass


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--model", type=Path)
    p.add_argument("--sha256", help="Expected SHA256 from the pinned GGUF artifact manifest")
    p.add_argument("--model-id", default="sensevoice-q8")
    p.add_argument("--token-file", type=Path)
    p.add_argument("--port", type=int, default=8767)
    p.add_argument("--device", choices=("cpu", "cuda", "vulkan"), default="cpu")
    p.add_argument("--device-id", help="Exact device UUID or hardware ID if multiple match")
    p.add_argument("--list-devices", action="store_true")
    p.add_argument("--managed-release", action="store_true", help=argparse.SUPPRESS)
    args = p.parse_args()
    import transcribe_cpp as tc
    commit = tc.native_commit()
    pin = MANAGED_RELEASE_PIN if args.managed_release else PIN
    if len(commit) < 7 or not pin.startswith(commit):
        p.error("native runtime commit does not match the pinned source checkout")
    devices = tc.backends()
    if args.list_devices:
        for d in devices:
            print(d.kind, d.name, d.device_uuid or d.device_id)
        return
    if not args.model or not args.token_file or not re.fullmatch(r"[0-9a-fA-F]{64}", args.sha256 or ""):
        p.error("model, artifact SHA256 and local token file are required")
    if not valid_id(args.model_id) or not 1024 <= args.port <= 65535:
        p.error("invalid model ID or port")
    with args.token_file.open("rb") as stream:
        token = stream.read(67).rstrip(b"\r\n").decode("ascii")
    if not re.fullmatch(r"[0-9a-f]{64}", token):
        p.error("token file must contain 64 lowercase hex characters")
    digest = hashlib.sha256()
    with args.model.open("rb") as model_file:
        for chunk in iter(lambda: model_file.read(1024 * 1024), b""):
            digest.update(chunk)
    if digest.hexdigest() != args.sha256.lower():
        p.error("model checksum mismatch")
    matches = [d for d in devices if d.kind == args.device and
               (not args.device_id or args.device_id in (d.device_uuid, d.device_id))]
    if len(matches) != 1:
        p.error("requested device is unavailable or ambiguous; use --list-devices and --device-id")
    with tc.Model(str(args.model), device=matches[0]) as model:
        caps = model.capabilities
        if caps.native_sample_rate != 16000:
            p.error("unsupported native sample rate")
        for language in ("ko", "en"):
            language_for(caps.languages, language)
        print("Ready:", model.arch, model.variant, model.device.kind, model.device.name,
              "native commit", commit, "model SHA256", digest.hexdigest(), flush=True)
        # Model stays loaded, each run gets a fresh session to avoid cross-segment history.
        def recognize(pcm, language):
            if caps.max_audio_ms and len(pcm) * 1000 > caps.max_audio_ms * 16000:
                raise ValueError("model input limit")
            with model.session() as session:
                result = session.run(pcm, task="transcribe", language=language, timestamps="none")
                return result.text, result.language or ""
        with Service(args.port, token, args.model_id, commit, caps.languages, recognize) as server:
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
