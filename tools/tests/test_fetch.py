import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, fetch, paths  # noqa: E402
from tests import synthetic_toolkit as tk  # noqa: E402


def quiet(*a, **k):
    pass


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-fetch-")
        self.archive = os.path.join(self.tmp, tk.archive_name())
        self.sha = tk.build_tarball(self.archive)
        self.cache = os.path.join(self.tmp, "cache")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def source(self, **over):
        doc = tk.lock_doc(self.archive, over.pop("sha", self.sha), over.pop("tree", None),
                          subdir=over.pop("subdir", "kit"))
        return fetch.parse_lock(json.dumps(doc)).get(None)


class Fetch(Base):
    def test_fetch_keeps_only_subdir_and_verifies(self):
        d = fetch.fetch(self.source(), self.cache, log=quiet)
        self.assertTrue(d.startswith(os.path.join(self.cache, "recompiler")))
        self.assertTrue(os.path.isfile(os.path.join(d, "tools", "run.py")))
        self.assertTrue(os.access(os.path.join(d, "tools", "run.py"), os.X_OK))
        self.assertEqual(os.readlink(os.path.join(d, "tools", "alias")), "data/table.txt")
        self.assertFalse(os.path.exists(os.path.join(d, "src")))
        for root, dirs, files in os.walk(self.cache):
            self.assertNotIn("never_unpacked.c", files)
        with open(os.path.join(d, fetch.MARKER)) as fh:
            marker = json.load(fh)
        self.assertEqual(marker["archive_sha256"], self.sha)
        self.assertEqual(marker["tree_sha256"], fetch.tree_digest(d))
        # second call: cached, verified, no download needed even offline
        self.assertEqual(fetch.fetch(self.source(), self.cache, offline=True, log=quiet), d)

    def test_pinned_tree_hash(self):
        d = fetch.fetch(self.source(), self.cache, log=quiet)
        tree = fetch.tree_digest(d)
        shutil.rmtree(self.cache)
        self.assertEqual(fetch.fetch(self.source(tree=tree), self.cache, log=quiet), d)
        shutil.rmtree(self.cache)
        with self.assertRaisesRegex(fetch.FetchError, "tree SHA-256 mismatch"):
            fetch.fetch(self.source(tree="0" * 64), self.cache, log=quiet)
        self.assertEqual(os.listdir(os.path.join(self.cache, "recompiler")), [])

    def test_whole_archive_when_no_subdir(self):
        d = fetch.fetch(self.source(subdir=""), self.cache, log=quiet)
        self.assertTrue(os.path.isfile(os.path.join(d, "README.md")))

    def test_sha_mismatch_discards_everything(self):
        with self.assertRaisesRegex(fetch.FetchError, "SHA-256 mismatch"):
            fetch.fetch(self.source(sha="f" * 64), self.cache, log=quiet)
        self.assertEqual(os.listdir(os.path.join(self.cache, "recompiler")), [])

    def test_tampered_cache_is_refetched_or_refused_offline(self):
        src = self.source()
        d = fetch.fetch(src, self.cache, log=quiet)
        with open(os.path.join(d, "LICENSE"), "a") as fh:
            fh.write("edited\n")
        self.assertIsNone(fetch.verify_cached(src, self.cache))
        with self.assertRaises(fetch.OfflineError):
            fetch.fetch(src, self.cache, offline=True, log=quiet)
        fetch.fetch(src, self.cache, log=quiet)
        self.assertEqual(fetch.verify_cached(src, self.cache), d)

    def test_offline_without_cache(self):
        with self.assertRaisesRegex(fetch.OfflineError, "offline mode"):
            fetch.fetch(self.source(), self.cache, offline=True, log=quiet)

    def test_offline_with_archive(self):
        src = self.source()
        src.url = "https://unreachable.invalid/" + tk.COMMIT
        d = fetch.fetch(src, self.cache, offline=True, archive=self.archive, log=quiet)
        self.assertIsNotNone(fetch.verify_cached(src, self.cache))
        self.assertTrue(os.path.isdir(d))

    def test_network_error_is_clear(self):
        src = self.source()
        src.url = "file:///nonexistent/" + tk.COMMIT + ".tar.gz"
        with self.assertRaisesRegex(fetch.FetchError, "download of .* failed"):
            fetch.fetch(src, self.cache, log=quiet)

    def test_cache_inside_repo_refused(self):
        with self.assertRaises(paths.OutsideRepoError):
            fetch.fetch(self.source(), os.path.join(paths.REPO_ROOT, ".ngb-cache"), log=quiet)
        self.assertFalse(os.path.exists(os.path.join(paths.REPO_ROOT, ".ngb-cache")))
        os.mkdir(os.path.join(self.tmp, "other-repo"))
        os.mkdir(os.path.join(self.tmp, "other-repo", ".git"))
        with self.assertRaisesRegex(paths.OutsideRepoError, "git work tree"):
            fetch.fetch(self.source(), os.path.join(self.tmp, "other-repo", "cache"), log=quiet)


def file_sha256(path):
    import hashlib
    with open(path, "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


class HostileArchives(Base):
    # Each hostile archive is pinned with its own hash, so the per-member checks are what stops it.
    def hostile(self, **kw):
        self.sha = tk.build_tarball(self.archive, **kw)
        return self.source()

    def repin(self):
        self.sha = file_sha256(self.archive)
        return self.source()

    def test_wrong_hash_unpacks_nothing(self):
        # Review F1 follow-up: hash first, then unpack. A hostile archive that does not match its pin must not
        # write a single member, not even inside the staging folder.
        import tarfile
        with tarfile.open(self.archive, "w:gz") as tf:
            tk._add(tf, tk.PREFIX + "kit", kind=tarfile.DIRTYPE)
            tk._add(tf, tk.PREFIX + "kit/a", kind=tarfile.DIRTYPE)
            tk._add(tf, tk.PREFIX + "kit/a/b", kind=tarfile.SYMTYPE, link="..")
            tk._add(tf, tk.PREFIX + "kit/a/b/c", kind=tarfile.SYMTYPE, link="../..")
            tk._add(tf, tk.PREFIX + "kit/a/b/c/evil.txt", b"x")
            tk._add(tf, tk.PREFIX + "kit/marker.txt", b"unpacked")
        calls = []
        real = fetch._extract
        fetch._extract = lambda *a, **k: calls.append(1) or real(*a, **k)
        try:
            with self.assertRaisesRegex(fetch.FetchError, "SHA-256 mismatch.*before anything was unpacked"):
                fetch.fetch(self.source(sha="0" * 64), self.cache, log=quiet)
        finally:
            fetch._extract = real
        self.assertEqual(calls, [])
        for dirpath, _, files in os.walk(self.tmp):
            self.assertNotIn("evil.txt", files, dirpath)
            self.assertNotIn("marker.txt", files, dirpath)
        self.assertEqual(os.listdir(os.path.join(self.cache, "recompiler")), [])  # temp copy removed too

    def test_archive_size_cap(self):
        old = fetch.MAX_ARCHIVE_BYTES
        fetch.MAX_ARCHIVE_BYTES = 100
        try:
            with self.assertRaisesRegex(fetch.FetchError, "larger than 100 bytes"):
                fetch.fetch(self.source(), self.cache, log=quiet)
        finally:
            fetch.MAX_ARCHIVE_BYTES = old
        self.assertEqual(os.listdir(os.path.join(self.cache, "recompiler")), [])

    def test_dotdot_member(self):
        src = self.hostile(extra={tk.PREFIX + "kit/../../evil.txt": b"x"})
        with self.assertRaisesRegex(fetch.FetchError, "unsafe"):
            fetch.fetch(src, self.cache, log=quiet)
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "evil.txt")))

    def test_absolute_member(self):
        src = self.hostile(extra={"/tmp/ngb-evil.txt": b"x"})
        with self.assertRaisesRegex(fetch.FetchError, "unsafe"):
            fetch.fetch(src, self.cache, log=quiet)

    def test_symlink_escape(self):
        src = self.hostile(symlink="../../outside")
        with self.assertRaisesRegex(fetch.FetchError, "outside the toolkit tree"):
            fetch.fetch(src, self.cache, log=quiet)
        src = self.hostile(symlink="/etc/passwd")
        with self.assertRaisesRegex(fetch.FetchError, "outside the toolkit tree"):
            fetch.fetch(src, self.cache, log=quiet)

    def test_symlink_chain_escape(self):
        # Each link passes the lexical check on its own: "a/b" -> ".." resolves to "kit/", and "a/b/c" -> "../.."
        # looks like "kit/" too, but really sits at kit/c and points two levels above the staging folder. The
        # archive is written before its hash is checked, so nothing may land outside even with a wrong hash.
        import tarfile
        with tarfile.open(self.archive, "w:gz") as tf:
            tk._add(tf, tk.PREFIX + "kit", kind=tarfile.DIRTYPE)
            tk._add(tf, tk.PREFIX + "kit/a", kind=tarfile.DIRTYPE)
            tk._add(tf, tk.PREFIX + "kit/a/b", kind=tarfile.SYMTYPE, link="..")
            tk._add(tf, tk.PREFIX + "kit/a/b/c", kind=tarfile.SYMTYPE, link="../..")
            tk._add(tf, tk.PREFIX + "kit/a/b/c/evil.txt", b"x")
        with self.assertRaisesRegex(fetch.FetchError, "outside the toolkit tree"):
            fetch.fetch(self.repin(), self.cache, log=quiet)
        for dirpath, _, files in os.walk(self.tmp):
            self.assertNotIn("evil.txt", files, dirpath)

    def test_member_written_through_existing_symlink(self):
        import tarfile
        with tarfile.open(self.archive, "w:gz") as tf:
            tk._add(tf, tk.PREFIX + "kit", kind=tarfile.DIRTYPE)
            tk._add(tf, tk.PREFIX + "kit/data.txt", b"inside")
            tk._add(tf, tk.PREFIX + "kit/link", kind=tarfile.SYMTYPE, link="data.txt")
            tk._add(tf, tk.PREFIX + "kit/link", b"overwrite through the link")
        with self.assertRaisesRegex(fetch.FetchError, "through a symlink"):
            fetch.fetch(self.repin(), self.cache, log=quiet)

    def test_not_an_archive(self):
        with open(self.archive, "wb") as fh:
            fh.write(b"not a tarball at all")
        with self.assertRaisesRegex(fetch.FetchError, "could not read the archive"):
            fetch.fetch(self.repin(), self.cache, log=quiet)


class LockFile(unittest.TestCase):
    def good(self):
        return tk.lock_doc("/x/" + tk.archive_name(), "a" * 64)

    def test_parse_errors(self):
        cases = [
            ("not json", "valid JSON"),
            (json.dumps({"schema": 2, "sources": {}}), "schema"),
        ]
        d = self.good(); d["sources"]["kit"]["commit"] = "abc"
        cases.append((json.dumps(d), "40-digit"))
        d = self.good(); d["sources"]["kit"]["url"] = "http://insecure/" + tk.COMMIT
        cases.append((json.dumps(d), "https"))
        d = self.good(); d["sources"]["kit"]["url"] = "https://example.invalid/other.tar.gz"
        cases.append((json.dumps(d), "does not name the pinned commit"))
        d = self.good(); d["sources"]["kit"]["archive_sha256"] = "XYZ"
        cases.append((json.dumps(d), "64 lower-case hex"))
        d = self.good(); d["sources"]["kit"]["subdir"] = "../up"
        cases.append((json.dumps(d), "subdir"))
        d = self.good(); d["sources"]["kit"]["archive_prefix"] = "noslash"
        cases.append((json.dumps(d), "archive_prefix"))
        d = self.good(); d["default"] = "other"
        cases.append((json.dumps(d), "default"))
        for text, msg in cases:
            with self.assertRaisesRegex(fetch.FetchError, msg):
                fetch.parse_lock(text)
        with self.assertRaisesRegex(fetch.FetchError, "not in"):
            fetch.parse_lock(json.dumps(self.good())).get("missing")

    def test_shipped_lock(self):
        lock = fetch.load_lock()
        self.assertEqual(lock.default, "ngbrecomp-xboxrecomp")
        ngb = lock.get("ngbrecomp-xboxrecomp")
        up = lock.get("xboxrecomp")
        # commits studied in docs/architecture/RECOMP_PIPELINE.md section 1
        self.assertEqual(ngb.commit, "7f884229d785780dc1ca5bd520352632ffe57b99")
        self.assertEqual(up.commit, "e71693bb389e604cefd2f39dc35cc18b1a8ff5c2")
        self.assertEqual(ngb.subdir, "xboxrecomp")      # ADR 0005: never unpack ngbrecomp's src/
        for s in (ngb, up):
            self.assertTrue(s.url.startswith("https://"))
            self.assertIsNotNone(s.tree_sha256)
        with open(os.path.join(paths.REPO_ROOT, "docs", "architecture", "RECOMP_PIPELINE.md")) as doc:
            text = doc.read()
        self.assertIn(ngb.commit, text)
        self.assertIn(up.commit, text)

    def test_cli(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["fetch-recompiler", "--list"]), 0)
        self.assertIn("*ngbrecomp-xboxrecomp", out.getvalue())
        tmp = tempfile.mkdtemp(prefix="ngb-fetch-cli-")
        try:
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(cli.main(["fetch-recompiler", "--offline", "--cache", tmp]), 3)
            self.assertIn("offline mode", err.getvalue())
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(cli.main(["fetch-recompiler", "--verify", "--cache", tmp]), 1)
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(cli.main(["fetch-recompiler", "--cache", paths.REPO_ROOT]), 5)
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main()
