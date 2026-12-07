import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
import zipfile
import tarfile
import io
import sys
import os
import socket
import time

path = Path(__file__).resolve().parents[2] / "data/asr-manager/manager.py"
spec = importlib.util.spec_from_file_location("manager", path)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

class ManagedTests(unittest.TestCase):
    def test_profile_and_catalog(self):
        self.assertEqual(m.profile("nemo", "nemotron", "cuda"), "nemo-0.3.1-cuda")
        for pair in [("nemo","qwen","cpu"), ("transcribe_cpp","nemotron","cuda"), ("nemo","nemotron","../")]:
            with self.assertRaises(m.Failure):
                m.profile(*pair)
        for filename, size, digest in list(m.NEMO_ARCHIVES.values()) + list(m.TC_ARCHIVES.values()) + [m.TC_BINDINGS]:
            self.assertTrue(m.hex64(digest))
            self.assertGreater(size, 0)

    def test_metadata_requires_publisher_revision_and_lfs_hash(self):
        meta = {"id":"publisher/model", "sha":"a"*40, "siblings":[{"rfilename":"model.gguf","lfs":{"sha256":"b"*64,"size":5}}]}
        self.assertEqual(m.parse_model_metadata(meta, "publisher/model", "model.gguf", 5), ("a"*40, "b"*64))
        for repo, size in [("other/model", 5), ("publisher/model", 6)]:
            with self.assertRaises(m.Failure):
                m.parse_model_metadata(meta, repo, "model.gguf", size)
        meta["siblings"][0]["lfs"].pop("sha256")
        with self.assertRaises(m.Failure):
            m.parse_model_metadata(meta, "publisher/model", "model.gguf", 5)

    def test_https_and_redirect_policy(self):
        self.assertEqual(m.trusted_url("https://github.com/a/b"), "https://github.com/a/b")
        for url in ("http://github.com/a", "https://github.com.evil.test/a", "https://x@github.com/a", "https://localhost/a"):
            with self.assertRaises(m.Failure):
                m.trusted_url(url)

    def test_archive_path_and_size(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ("../escape","C:/bad","/absolute","a\\b","a:stream","dir/CON.txt","trailing."):
                with self.assertRaises(m.Failure):
                    m.archive_path(root,name)
            safe = root/"safe.zip"
            with zipfile.ZipFile(safe,"w") as z:
                z.writestr("bin/runtime.dll",b"ok")
            m.extract(safe,root/"out")
            self.assertEqual((root/"out/bin/runtime.dll").read_bytes(),b"ok")
            with self.assertRaises(m.Failure):
                m.extract(safe,root/"small",max_size=1)
            unsafe = root/"bad.zip"
            with zipfile.ZipFile(unsafe,"w") as z:
                z.writestr("../escape",b"no")
            with self.assertRaises(m.Failure):
                m.extract(unsafe,root/"bad")
            self.assertFalse((root/"escape").exists())

    def test_tar_links_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root/"bad.tar.gz"
            with tarfile.open(archive,"w:gz") as t:
                entry = tarfile.TarInfo("bad")
                entry.type = tarfile.SYMTYPE
                entry.linkname = "../escape"
                t.addfile(entry)
            with self.assertRaises(m.Failure):
                m.extract(archive,root/"out")

    def test_package_leases(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            with m.lease(root,"profile",False):
                with m.lease(root,"profile",False):
                    with self.assertRaises(m.Failure):
                        with m.lease(root,"profile",True):
                            self.fail("exclusive lease during active service")
            with m.lease(root,"profile",True):
                pass

    @unittest.skipUnless(os.name == "nt", "Windows TCP ownership")
    def test_windows_listener_ownership(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            port = listener.getsockname()[1]
            deadline = time.monotonic() + 3
            while not m.owns_port(os.getpid(), port) and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(m.owns_port(os.getpid(), port))
            self.assertFalse(m.owns_port(0, port))

    def test_abandoned_staging_cleanup_is_profile_scoped(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            stale = root / ".stage-nemo-0.3.1-cpu-abandoned"
            other = root / ".stage-nemo-0.3.1-cuda-active"
            installed = root / "nemo-0.3.1-cpu"
            for folder in (stale, other, installed):
                folder.mkdir()
                (folder / "file").write_bytes(b"fixture")
            with m.lease(root, "nemo-0.3.1-cpu", True):
                m.clean_abandoned_stages(root, "nemo-0.3.1-cpu")
            self.assertFalse(stale.exists())
            self.assertTrue(other.exists())
            self.assertTrue(installed.exists())

    def test_installed_file_manifest_detects_change(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            (root/"runtime.dll").write_bytes(b"first")
            manifest=m.tree_files(root)
            (root/"runtime.dll").write_bytes(b"other")
            self.assertNotEqual(m.tree_files(root), manifest)

if __name__=="__main__":
    unittest.main()
