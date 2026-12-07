"""Unit tests for release tagging and package checksum scripts."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / "scripts"


def import_script(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


compute_tag = import_script("compute_release_tag", SCRIPTS / "compute_release_tag.py")


class ReleaseScriptsTest(unittest.TestCase):
    def test_first_release_uses_initial_version(self):
        self.assertEqual(compute_tag.compute_next_tag([], "patch"), "v0.1.0")
        self.assertEqual(compute_tag.compute_next_tag([], "minor"), "v0.1.0")
        self.assertEqual(compute_tag.compute_next_tag([], "major"), "v1.0.0")

    def test_semver_bumps_from_latest_stable_tag(self):
        tags = ["v0.1.0", "v0.2.0-rc.1", "v0.1.9", "v0.1.10"]
        self.assertEqual(compute_tag.compute_next_tag(tags, "patch"), "v0.1.11")
        self.assertEqual(compute_tag.compute_next_tag(tags, "minor"), "v0.2.0")
        self.assertEqual(compute_tag.compute_next_tag(tags, "major"), "v1.0.0")

    def test_custom_version_normalization_and_prerelease(self):
        self.assertEqual(compute_tag.compute_next_tag([], "custom", "0.1.0"), "v0.1.0")
        self.assertEqual(compute_tag.compute_next_tag(["v0.1.0"], "custom", "v0.2.0-rc.1"), "v0.2.0-rc.1")

    def test_rejects_duplicate_and_invalid_tags(self):
        with self.assertRaises(ValueError):
            compute_tag.compute_next_tag(["v0.1.0"], "custom", "0.1.0")
        with self.assertRaises(ValueError):
            compute_tag.compute_next_tag([], "custom", "")
        with self.assertRaises(ValueError):
            compute_tag.compute_next_tag([], "custom", "v1.2")

    def test_package_checksums_verify_and_write_sums(self):
        with tempfile.TemporaryDirectory(prefix="kiseki-checksums-") as temp_dir:
            pkg_dir = Path(temp_dir)
            pkg = pkg_dir / "KisekiInput-0.1.0-Linux-x86_64.tar.gz"
            pkg.write_bytes(b"package-bytes")
            subprocess.run([sys.executable, str(SCRIPTS / "package_checksums.py"), str(pkg_dir)], check=True)
            sums = pkg_dir / "SHA256SUMS.txt"
            subprocess.run(
                [sys.executable, str(SCRIPTS / "package_checksums.py"), str(pkg_dir), "--verify", "--write-sums", str(sums)],
                check=True,
            )
            self.assertIn(pkg.name, sums.read_text(encoding="ascii"))
            # Adding an unexpected file must fail --verify
            (pkg_dir / "extra.txt").write_text("rogue", encoding="utf-8")
            failed = subprocess.run(
                [sys.executable, str(SCRIPTS / "package_checksums.py"), str(pkg_dir), "--verify"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(failed.returncode, 0)


if __name__ == "__main__":
    unittest.main()
