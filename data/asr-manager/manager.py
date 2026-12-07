"""Explicit, per-OBS-profile managed Windows ASR packages. No shell/pip/compiler required."""
import argparse
import contextlib
import ctypes
import hashlib
import http.client
import json
import os
from pathlib import Path, PurePosixPath
import re
import secrets
import shutil
import socket
import stat
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.parse
import urllib.request
import zipfile

NEMO_PIN = "abb0523d8c9cd47737ebf0f6cbe389e5537ff0f8"
TRANSCRIBE_PIN = "af4ea6d44ebf23ab6b70b6d698b8bb50d2ec3982"
MAX_EXPANDED = 4 * 1024**3
MAX_METADATA = 4 * 1024**2
NEMO_RELEASE = "https://github.com/NVIDIA/NeMo-Speech.cpp/releases/download/v0.3.1/"
TC_RELEASE = "https://github.com/handy-computer/transcribe.cpp/releases/download/v0.5.2/"
NEMO_ARCHIVES = {
    "cpu": ("nemo-speech-0.3.1-windows-x86_64-cpu.zip", 8704456, "18b422adc6866fcc0778c6505a5ea0bd5d4e10e4916cde6b8687b63ac25ae3c8"),
    "cuda": ("nemo-speech-0.3.1-windows-x86_64-cuda.zip", 508634333, "bb10ec6dc4bbc0b385a3a8c104ec85e64453a66b55ed1b7634fb978ea3844279"),
    "vulkan": ("nemo-speech-0.3.1-windows-x86_64-vulkan.zip", 22426828, "3427c6c73003fbb68faa6ff1c0a71adabf22a1814688da6bde05ed8a144a91ea"),
}
TC_ARCHIVES = {
    "cuda": ("transcribe-native-0.5.2-windows-x86_64-cuda.tar.gz", 260329056, "ad6690801b372bccae540c78c6c8b85549d1be75a517e565e82b45015488fff0"),
    "cpu-vulkan": ("transcribe-native-0.5.2-windows-x86_64-cpu-vulkan.tar.gz", 17825819, "1a6e671b2cbf12020772583b14aad0ee0b23b8264cd5fec376fee1112eb028ae"),
}
TC_BINDINGS = ("transcribe_cpp-0.5.2-py3-none-any.whl", 50752, "1507fe72e8f4d016c8aa2dfc0b33e5b9dd359e9a09cec9b4d745f9f2bc779a05")
MODELS = {
    "nemotron": ("nvidia/nemotron-3.5-asr-streaming-0.6b", "nemotron-3.5-asr-streaming-0.6b.q8_0.gguf", 741548352,
                 "1c8deaecc64b91f034d73e08dd8b64625eb3395d", "a5c435f294eea8f88ce68dd27b8c3bfea7f777cb2fbba04fcd30eaa555f429ae"),
    "sensevoice": ("handy-computer/SenseVoiceSmall-gguf", "SenseVoiceSmall-Q8_0.gguf", 252684608, None, None),
    "qwen": ("handy-computer/Qwen3-ASR-0.6B-gguf", "Qwen3-ASR-0.6B-Q8_0.gguf", 850423456, None, None),
}


class Failure(Exception):
    pass


def emit(message):
    print(message, flush=True)


def hex64(s):
    return isinstance(s, str) and re.fullmatch("[0-9a-f]{64}", s) is not None


def hex40(s):
    return isinstance(s, str) and re.fullmatch("[0-9a-f]{40}", s) is not None


def profile(backend, model, device):
    if device not in ("cuda", "vulkan", "cpu"):
        raise Failure("Invalid device")
    if backend == "nemo" and model == "nemotron":
        return "nemo-0.3.1-" + device
    if backend == "transcribe_cpp" and model in ("sensevoice", "qwen"):
        return "transcribe-0.5.2-" + model + "-" + device
    raise Failure("Invalid ASR model/backend combination")


def trusted_url(url):
    p = urllib.parse.urlsplit(url)
    host = p.hostname or ""
    if (p.scheme != "https" or p.username or p.password or p.port not in (None, 443)
        or not (host in ("github.com", "huggingface.co", "hf.co")
                or host.endswith(".githubusercontent.com") or host.endswith(".huggingface.co")
                or host.endswith(".hf.co"))):
        raise Failure("Untrusted package URL or redirect")
    return url


class Redirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        trusted_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def open_remote(url):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), Redirect())
    return opener.open(urllib.request.Request(trusted_url(url), headers={"User-Agent": "LocalVocal-ASR-Manager/1"}), timeout=30)


def sha_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def model_pin(model):
    repo, name, size, revision, digest = MODELS[model]
    if revision:
        return revision, digest
    # Trust only the allowlisted publisher's HTTPS metadata. Resolve to an immutable
    # revision and its independently advertised Git LFS digest BEFORE transferring weights.
    url = "https://huggingface.co/api/models/" + repo + "/revision/main?blobs=true"
    with open_remote(url) as response:
        raw = response.read(MAX_METADATA + 1)
    if len(raw) > MAX_METADATA:
        raise Failure("Model metadata too large")
    return parse_model_metadata(json.loads(raw), repo, name, size)


def parse_model_metadata(meta, repo, name, expected_size):
    if meta.get("id", meta.get("modelId")) != repo or not hex40(meta.get("sha")):
        raise Failure("Publisher revision metadata missing")
    matches = [v for v in meta.get("siblings", []) if v.get("rfilename") == name]
    if len(matches) != 1:
        raise Failure("Model filename missing or ambiguous")
    lfs = matches[0].get("lfs") or {}
    digest = lfs.get("sha256", lfs.get("oid"))
    if not hex64(digest) or lfs.get("size", matches[0].get("size")) != expected_size:
        raise Failure("Published LFS hash or size missing/mismatched")
    return meta["sha"], digest


def download(url, path, size, sha):
    if not hex64(sha) or not isinstance(size, int) or size <= 0 or size > MAX_EXPANDED:
        raise Failure("Missing package integrity pin")
    digest = hashlib.sha256()
    count = 0
    began = time.monotonic()
    report = 0
    with open_remote(url) as response, path.open("xb") as stream:
        while True:
            chunk = response.read(1024 * 1024)
            if not chunk:
                break
            count += len(chunk)
            if count > size or time.monotonic() - began > 1800:
                raise Failure("Download size or time limit exceeded")
            digest.update(chunk)
            stream.write(chunk)
            percent = count * 100 // size
            if percent >= report + 10:
                emit("Downloading " + str(percent) + "%")
                report = percent
    if count != size or digest.hexdigest() != sha:
        raise Failure("Downloaded package failed SHA-256/size verification")


def archive_path(root, name):
    # Windows path aliases, drive/UNC paths, ADS, dot traversal, trailing dots/spaces,
    # and device names must never become executable-file destinations.
    if not isinstance(name, str) or "\\" in name or "\x00" in name or ":" in name:
        raise Failure("Unsafe archive path")
    p = PurePosixPath(name)
    if p.is_absolute() or not p.parts or any(
        x in ("", ".", "..") or x.endswith((".", " ")) or
        re.fullmatch(r"(?i)(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\..*)?", x)
        for x in p.parts):
        raise Failure("Unsafe archive path")
    dest = root.joinpath(*p.parts)
    if not dest.resolve().is_relative_to(root.resolve()):
        raise Failure("Archive path escaped staging")
    return dest


def extract(archive, target, max_size=MAX_EXPANDED):
    target.mkdir(parents=True, exist_ok=True)
    total = 0
    seen = set()
    def write(name, size, source):
        nonlocal total
        dest = archive_path(target, name)
        key = str(dest).casefold()
        if key in seen or dest.exists() or size < 0:
            raise Failure("Duplicate archive file")
        seen.add(key)
        total += size
        if total > max_size or len(seen) > 10000:
            raise Failure("Archive expansion limit exceeded")
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open("xb") as out:
            remaining = size
            while remaining:
                chunk = source.read(min(remaining, 1024 * 1024))
                if not chunk:
                    raise Failure("Truncated archive file")
                out.write(chunk)
                remaining -= len(chunk)
            if source.read(1):
                raise Failure("Archive file exceeds declared size")
    if archive.suffix in (".zip", ".whl"):
        with zipfile.ZipFile(archive) as z:
            for item in z.infolist():
                archive_path(target, item.filename)
                mode = (item.external_attr >> 16) & 0xffff
                if stat.S_ISLNK(mode) or (stat.S_IFMT(mode) not in (0, stat.S_IFREG, stat.S_IFDIR)):
                    raise Failure("Archive links/special files forbidden")
                if item.is_dir():
                    continue
                with z.open(item) as source:
                    write(item.filename, item.file_size, source)
    else:
        with tarfile.open(archive, "r:gz") as tar:
            for item in tar:
                if item.isdir() and item.name in (".", "./"):
                    continue
                archive_path(target, item.name)
                if item.isdir():
                    continue
                if not item.isfile():
                    raise Failure("Archive links/special files forbidden")
                with tar.extractfile(item) as source:
                    write(item.name, item.size, source)


def reparse(path):
    s = path.lstat()
    return path.is_symlink() or bool(getattr(s, "st_file_attributes", 0) & 0x400)


def tree_files(root):
    if reparse(root):
        raise Failure("Managed package root is a link")
    found = {}
    for directory, dirs, files in os.walk(root, followlinks=False):
        for name in dirs + files:
            p = Path(directory) / name
            if reparse(p):
                raise Failure("Managed package contains a link")
        for name in files:
            p = Path(directory) / name
            relative = p.relative_to(root).as_posix()
            if relative != "receipt.json":
                found[relative] = {"size": p.stat().st_size, "sha256": sha_file(p)}
    return found


def one(root, name):
    matches = [p for p in root.rglob(name) if p.is_file()]
    if len(matches) != 1:
        raise Failure("Runtime file missing or ambiguous: " + name)
    return matches[0]


@contextlib.contextmanager
def lease(root, key, exclusive):
    # Shared service leases permit separate language filters. Installs/removal are
    # exclusive, including across OBS processes. OS releases leases on process death.
    root.mkdir(parents=True, exist_ok=True)
    if reparse(root):
        raise Failure("Managed config root is a link")
    lockpath = root / (key + ".lock")
    if lockpath.exists() and reparse(lockpath):
        raise Failure("Managed lock is a link")
    with lockpath.open("a+b") as file:
        if os.name == "nt":
            import msvcrt
            from ctypes import wintypes
            class Overlapped(ctypes.Structure):
                _fields_ = [("Internal", ctypes.c_size_t), ("InternalHigh", ctypes.c_size_t),
                            ("Offset", wintypes.DWORD), ("OffsetHigh", wintypes.DWORD), ("hEvent", wintypes.HANDLE)]
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.LockFileEx.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, ctypes.POINTER(Overlapped)]
            kernel.UnlockFileEx.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, ctypes.POINTER(Overlapped)]
            handle = msvcrt.get_osfhandle(file.fileno())
            ov = Overlapped()
            if not kernel.LockFileEx(handle, 1 | (2 if exclusive else 0), 0, 1, 0, ctypes.byref(ov)):
                raise Failure("Package is in use or installation is already running")
            try:
                yield
            finally:
                kernel.UnlockFileEx(handle, 0, 1, 0, ctypes.byref(ov))
        else:
            import fcntl
            try:
                fcntl.flock(file, (fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH) | fcntl.LOCK_NB)
            except BlockingIOError as exc:
                raise Failure("Package in use") from exc
            try:
                yield
            finally:
                fcntl.flock(file, fcntl.LOCK_UN)


def verify(root, backend, model, device):
    key = profile(backend, model, device)
    target = root / key
    if not target.is_dir() or reparse(target):
        raise Failure("Not installed; open Manage ASR engines")
    receipt_path = target / "receipt.json"
    if reparse(receipt_path) or receipt_path.stat().st_size > MAX_METADATA:
        raise Failure("Invalid installation receipt")
    receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    repo, name, size, revision, digest = MODELS[model]
    if (receipt.get("schema") != 1 or receipt.get("profile") != key or
        receipt.get("runtime_revision") != (NEMO_PIN if backend == "nemo" else TRANSCRIBE_PIN) or
        not hex40(receipt.get("model_revision")) or not hex64(receipt.get("model_sha256")) or
        (revision is not None and (receipt["model_revision"] != revision or receipt["model_sha256"] != digest))):
        raise Failure("Installation receipt does not match approved profile")
    weight = target / name
    if not weight.is_file() or weight.stat().st_size != size:
        raise Failure("Model file missing or size mismatch")
    actual = tree_files(target)
    if actual != receipt.get("files") or actual[name]["sha256"] != receipt["model_sha256"]:
        raise Failure("Installed file integrity verification failed; remove and reinstall")
    if backend == "nemo":
        one(target / "runtime", "nemo-speech.exe")
    else:
        one(target / "runtime", "transcribe.dll")
        if not (target / "bindings/transcribe_cpp/__init__.py").is_file():
            raise Failure("Python binding missing")
    return target, receipt


def clean_abandoned_stages(root, key):
    # Called only under this profile's exclusive lease. A cancelled QProcess may
    # leave an unactivated stage, but never a partially installed profile.
    for stage in root.glob(".stage-" + key + "-*"):
        if not stage.is_dir() or reparse(stage):
            raise Failure("Unsafe abandoned package staging directory")
        for directory, dirs, files in os.walk(stage, followlinks=False):
            for name in dirs + files:
                if reparse(Path(directory) / name):
                    raise Failure("Unsafe abandoned staging contents")
        shutil.rmtree(stage)


def install(root, backend, model, device):
    key = profile(backend, model, device)
    target = root / key
    with lease(root, key, True):
        clean_abandoned_stages(root, key)
        if target.exists():
            verify(root, backend, model, device)
            emit("Already installed and verified")
            return
        stage = Path(tempfile.mkdtemp(prefix=".stage-" + key + "-", dir=root))
        try:
            if backend == "nemo":
                packages = [(NEMO_RELEASE, NEMO_ARCHIVES[device], "runtime")]
            else:
                packages = [(TC_RELEASE, TC_ARCHIVES["cuda" if device == "cuda" else "cpu-vulkan"], "runtime"),
                            (TC_RELEASE, TC_BINDINGS, "bindings")]
            for prefix, (filename, size, sha), folder in packages:
                emit("Downloading verified " + folder)
                archive = stage / filename
                download(prefix + filename, archive, size, sha)
                emit("Extracting verified " + folder)
                extract(archive, stage / folder)
                archive.unlink()
            repo, name, size, _, _ = MODELS[model]
            rev, digest = model_pin(model)
            emit("Downloading pinned model weights")
            url = "https://huggingface.co/" + repo + "/resolve/" + rev + "/" + name
            download(url, stage / name, size, digest)
            if backend == "nemo":
                one(stage / "runtime", "nemo-speech.exe")
            else:
                one(stage / "runtime", "transcribe.dll")
                if not (stage / "bindings/transcribe_cpp/__init__.py").is_file():
                    raise Failure("Python binding missing")
            emit("Recording installed file checksums")
            receipt = {"schema": 1, "profile": key,
                       "runtime_revision": NEMO_PIN if backend == "nemo" else TRANSCRIBE_PIN,
                       "model_revision": rev, "model_sha256": digest, "files": tree_files(stage)}
            (stage / "receipt.json").write_text(json.dumps(receipt, sort_keys=True), encoding="utf-8")
            stage.rename(target)  # Atomic activation; never replace an existing package.
            verify(root, backend, model, device)
            emit("Installed and verified. Select managed ASR in the filter.")
        finally:
            if stage.exists():
                shutil.rmtree(stage)


def remove(root, backend, model, device):
    key = profile(backend, model, device)
    with lease(root, key, True):
        clean_abandoned_stages(root, key)
        target = root / key
        if target.exists():
            if reparse(target) or not target.is_dir():
                raise Failure("Unsafe package location")
            # No following symlinks/reparse points even if the installed package was damaged.
            for directory, dirs, files in os.walk(target, followlinks=False):
                for name in dirs + files:
                    if reparse(Path(directory) / name):
                        raise Failure("Unsafe package contents; cannot remove automatically")
            shutil.rmtree(target)
        emit("Removed")


def job_guard():
    # Assign the supervisor itself to a private kill-on-close Job Object before
    # creating children. Windows closes the non-inherited handle even on crash.
    from ctypes import wintypes
    class Basic(ctypes.Structure):
        _fields_ = [("per_process", ctypes.c_longlong), ("per_job", ctypes.c_longlong),
                    ("flags", wintypes.DWORD), ("min_working", ctypes.c_size_t),
                    ("max_working", ctypes.c_size_t), ("active_limit", wintypes.DWORD),
                    ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD), ("scheduling", wintypes.DWORD)]
    class IO(ctypes.Structure):
        _fields_ = [(x, ctypes.c_ulonglong) for x in ("reads", "writes", "other", "read_bytes", "write_bytes", "other_bytes")]
    class Extended(ctypes.Structure):
        _fields_ = [("basic", Basic), ("io", IO), ("process_mem", ctypes.c_size_t),
                    ("job_mem", ctypes.c_size_t), ("peak_process", ctypes.c_size_t), ("peak_job", ctypes.c_size_t)]
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    k.CreateJobObjectW.restype = wintypes.HANDLE
    k.GetCurrentProcess.restype = wintypes.HANDLE
    k.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    k.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    k.CloseHandle.argtypes = [wintypes.HANDLE]
    job = k.CreateJobObjectW(None, None)
    info = Extended()
    info.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not job or not k.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)) or not k.AssignProcessToJobObject(job, k.GetCurrentProcess()):
        if job:
            k.CloseHandle(job)
        raise Failure("Cannot establish Windows child-process ownership")
    # Keep open until process exit; closing it explicitly would kill this supervisor too.
    return job


def owns_port(pid, port):
    from ctypes import wintypes
    api = ctypes.WinDLL("iphlpapi", use_last_error=True)
    get = api.GetExtendedTcpTable
    get.argtypes = [ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD), wintypes.BOOL, wintypes.ULONG, ctypes.c_int, wintypes.ULONG]
    get.restype = wintypes.DWORD
    n = wintypes.DWORD()
    if get(None, ctypes.byref(n), False, socket.AF_INET, 3, 0) != 122 or n.value > MAX_METADATA:
        return False
    buf = ctypes.create_string_buffer(n.value)
    if get(buf, ctypes.byref(n), False, socket.AF_INET, 3, 0):
        return False
    count = ctypes.c_uint32.from_buffer_copy(buf.raw[:4]).value
    if count > (n.value - 4) // 24:
        return False
    address = int.from_bytes(socket.inet_aton("127.0.0.1"), "little")
    for i in range(count):
        row = (ctypes.c_uint32 * 6).from_buffer_copy(buf.raw[4+i*24:28+i*24])
        if row[0] == 2 and row[1] == address and socket.ntohs(row[2] & 65535) == port and row[5] == pid:
            return True
    return False


def loopback(port, method, path, headers=None, body=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=0.8)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        response = conn.getresponse()
        data = response.read(65537)
        if response.status != 200 or len(data) > 65536:
            return None
        return data
    except (OSError, http.client.HTTPException):
        return None
    finally:
        conn.close()


def ready(child, port, backend, model_id, token):
    if child.poll() is not None or not owns_port(child.pid, port):
        return False
    if backend == "nemo":
        if loopback(port, "GET", "/ready") is None:
            return False
        data = loopback(port, "GET", "/v1/models")
        try:
            return any(x.get("id") == model_id for x in json.loads(data or b"{}").get("data", []))
        except (ValueError, TypeError, AttributeError):
            return False
    data = loopback(port, "POST", "/v1/somang/transcribe", {
        "Content-Type": "application/octet-stream", "X-Somang-Token": token,
        "X-Somang-Model": model_id, "X-Somang-Request": "0", "X-Somang-Language": "ko"}, b"\x00\x00")
    try:
        doc = json.loads(data or b"{}")
        commit = doc.get("runtime_commit", "")
        return (doc.get("protocol") == 1 and doc.get("request_id") == "0" and doc.get("model") == model_id
                and doc.get("language") == "ko" and doc.get("frames") == 1 and doc.get("text") == ""
                and isinstance(commit, str) and len(commit) >= 7 and TRANSCRIBE_PIN.startswith(commit))
    except (ValueError, TypeError, AttributeError):
        return False


def stop_child(child):
    if child and child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=2)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=2)


def transcribe_worker(args):
    # Embedded CPython ignores PYTHONPATH; explicitly use only the verified wheel.
    import runpy
    target = Path(args.worker_dir)
    lib = one(target / "runtime", "transcribe.dll")
    os.environ["TRANSCRIBE_LIBRARY"] = str(lib)
    # Keep all library-directory handles alive while the native runtime is loaded.
    dll_dirs = [os.add_dll_directory(str(p)) for p in sorted({x.parent for x in (target / "runtime").rglob("*.dll")})]
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(target / "bindings"))
    service = Path(__file__).with_name("service.py")
    sys.argv = [str(service), "--managed-release", "--model", str(target / MODELS[args.model][1]),
                "--sha256", args.model_sha, "--token-file", args.token_file,
                "--model-id", args.model, "--port", str(args.port), "--device", args.device]
    if args.device_id:
        sys.argv += ["--device-id", args.device_id]
    runpy.run_path(str(service), run_name="__main__")
    del dll_dirs


def serve(args, root):
    if os.name != "nt":
        raise Failure("Managed runtime is Windows x64 only")
    key = profile(args.backend, args.model, args.device)
    if not (0 <= args.gpu <= 15 and args.right_context in (0, 1, 3, 6, 13) and 200 <= args.endpoint <= 2000):
        raise Failure("Invalid managed service settings")
    if len(args.device_id) > 256:
        raise Failure("Device ID too long")
    job = job_guard()
    stop = threading.Event()
    def watch_parent():
        try:
            sys.stdin.readline()
        finally:
            stop.set()
    threading.Thread(target=watch_parent, daemon=True).start()
    with lease(root, key, False):
        target, receipt = verify(root, args.backend, args.model, args.device)
        if stop.is_set():
            return
        with tempfile.TemporaryDirectory(prefix="session-", dir=root) as tmp:
            token = secrets.token_hex(32)
            token_file = Path(tmp) / "token.txt"
            token_file.write_text(token, encoding="ascii")
            # Pick an unused local port, then require the launched PID to own the
            # exact listener and complete a protocol/model readiness check.
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reserve:
                reserve.bind(("127.0.0.1", 0))
                port = reserve.getsockname()[1]
            model_id = "somang-nemotron-3.5-q8" if args.backend == "nemo" else args.model
            env = os.environ.copy()
            for name in ("PYTHONHOME", "PYTHONPATH", "TRANSCRIBE_LIBRARY", "NEMO_SPEECH_HTTP_API_KEY"):
                env.pop(name, None)
            system = Path(env.get("SystemRoot", r"C:\Windows"))
            env["PATH"] = str(system / "System32") + ";" + str(system)
            if args.backend == "nemo":
                exe = one(target / "runtime", "nemo-speech.exe")
                cmd = [str(exe), "serve", "--host", "127.0.0.1", "--port", str(port),
                       "--asr.model.path", str(target / MODELS[args.model][1]),
                       "--asr.model.name", model_id, "--device", ("cpu" if args.device == "cpu" else args.device + ":" + str(args.gpu)),
                       "--endpointing", "--stop-history-eou-ms", str(args.endpoint),
                       "--asr.streaming.rnnt_right_context", str(args.right_context)]
                cwd = exe.parent
            else:
                cmd = [sys.executable, "-B", str(Path(__file__).resolve()), "worker",
                       "--root", str(root), "--backend", args.backend, "--model", args.model,
                       "--device", args.device, "--device-id", args.device_id, "--worker-dir", str(target),
                       "--model-sha", receipt["model_sha256"], "--token-file", str(token_file), "--port", str(port)]
                cwd = target
            child = None
            try:
                child = subprocess.Popen(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
                deadline = time.monotonic() + 150
                while not stop.is_set() and time.monotonic() < deadline:
                    if child.poll() is not None:
                        raise Failure("Managed runtime exited before readiness; check driver/device compatibility")
                    if ready(child, port, args.backend, model_id, token):
                        emit("READY " + json.dumps({"port": port, "model": model_id,
                             "token": token if args.backend == "transcribe_cpp" else ""}, separators=(",", ":")))
                        while not stop.wait(0.2):
                            if child.poll() is not None:
                                raise Failure("Managed runtime exited")
                        return
                    stop.wait(0.2)
                if not stop.is_set():
                    raise Failure("Managed runtime readiness timed out")
            finally:
                stop_child(child)
    del job


def main():
    p = argparse.ArgumentParser()
    p.add_argument("action", choices=("install", "verify", "remove", "serve", "worker"))
    p.add_argument("--root", required=True)
    p.add_argument("--backend", required=True)
    p.add_argument("--model", required=True)
    p.add_argument("--device", required=True)
    p.add_argument("--device-id", default="")
    p.add_argument("--gpu", type=int, default=0)
    p.add_argument("--right-context", type=int, default=1)
    p.add_argument("--endpoint", type=int, default=800)
    p.add_argument("--worker-dir")
    p.add_argument("--model-sha")
    p.add_argument("--token-file")
    p.add_argument("--port", type=int)
    args = p.parse_args()
    root = Path(args.root).absolute()
    try:
        key = profile(args.backend, args.model, args.device)
        if args.action == "worker":
            transcribe_worker(args)
        elif args.action == "install":
            install(root, args.backend, args.model, args.device)
        elif args.action == "verify":
            with lease(root, key, False):
                verify(root, args.backend, args.model, args.device)
                emit("Installed and verified")
        elif args.action == "remove":
            remove(root, args.backend, args.model, args.device)
        else:
            serve(args, root)
    except Failure as exc:
        emit("ERROR " + str(exc))
        return 1
    except Exception:
        # Avoid printing URL query strings, environment, token files, or model input.
        emit("ERROR Managed ASR operation failed (network, disk, integrity, or runtime dependency)")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
