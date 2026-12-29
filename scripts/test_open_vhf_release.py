# SPDX-License-Identifier: GPL-3.0-only
"""Offline policy and fault injection. Never call the live API."""

import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import open_vhf_release as policy

VERSION = "0.0.6"
COMMIT = "a" * 40


class Policy(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name) / "input"
        self.dest = self.root.parent / "assets"
        for group, names in policy.layouts(VERSION).items():
            folder = self.root / group
            folder.mkdir(parents=True)
            for name in names:
                (folder / name).write_text(name)
        self.win = self.root / "build-open-vhf-windows-x64"
        self.image = next((self.root / "build-Linux-AppImage-aarch64").iterdir())

    def test_full_inventory(self):
        self.assertEqual(len(policy.layouts(VERSION)), 35)
        self.assertEqual(len(policy.inventory(self.root, VERSION)), 42)

    def invalid(self):
        self.assertRaises(ValueError, policy.inventory, self.root, VERSION)

    def test_extra(self):
        (self.win / "other.exe").touch()
        self.invalid()

    def test_missing(self):
        self.image.unlink()
        self.invalid()

    def test_wrong_producer(self):
        self.image.rename(self.win / self.image.name)
        self.invalid()

    def test_partial_extension(self):
        dmg = next(self.root.glob("*/*.dmg"))
        dmg.rename(dmg.with_suffix(".dmg.part"))
        self.invalid()

    def test_duplicate_arch(self):
        self.image.rename(self.image.with_name("other_x86_64.AppImage"))
        self.invalid()

    def test_empty_msi(self):
        next(self.win.glob("*.msi")).write_bytes(b"")
        self.invalid()

    def test_symlink(self):
        self.image.unlink()
        self.image.symlink_to(next(self.win.iterdir()))
        self.invalid()

    def test_wrong_version(self):
        self.assertRaises(ValueError, policy.inventory, self.root, "0.0.7")

    def test_elf_architecture(self):
        for machine in (62, 183):
            self.image.write_bytes(b"\x7fELF\x02\x01\0\0AI\x02" + bytes(7) + machine.to_bytes(2, "little"))
            if machine == 62:
                self.assertRaises(ValueError, policy.check_file, self.image, VERSION, COMMIT)
            else:
                policy.check_file(self.image, VERSION, COMMIT)

    def test_wrong_unix_package_version(self):
        path = next(self.root.glob("*/sunshine*.apk"))
        with patch.object(policy.subprocess, "check_output", return_value="pkgname = sunshine\narch = aarch64\npkgver = 0.0.4-r0\n"):
            self.assertRaises(ValueError, policy.check_file, path, VERSION, COMMIT)

    def test_wrong_freebsd_abi(self):
        path = next(self.root.glob("*/*.pkg"))
        data = policy.json.dumps(dict(name="Sunshine", version=VERSION, abi="FreeBSD:15:arm64"))
        with patch.object(policy.subprocess, "check_output", return_value=data):
            self.assertRaises(ValueError, policy.check_file, path, VERSION, COMMIT)

    def test_wrong_flatpak_type(self):
        path = next(self.root.glob("*/sunshine_debug_x86_64.flatpak"))
        path.write_bytes(b"flatpak\0app/dev.lizardbyte.app.Sunshine/x86_64/master")
        self.assertRaises(ValueError, policy.check_file, path, VERSION, COMMIT)

    def test_pe_architecture_commit_and_license(self):
        path = next(self.win.glob("*.zip"))
        with patch.object(policy, "LICENSE_HASH", policy.hashlib.sha256(b"MIT\n").hexdigest()):
            for arch, commit, license_data, valid in (
                (0x8664, COMMIT, b"MIT\r\n", True), (0xAA64, COMMIT, b"MIT\n", False),
                (0x8664, "b" * 40, b"MIT\n", False), (0x8664, COMMIT, b"wrong", False),
            ):
                with zipfile.ZipFile(path, "w") as z:
                    pe = b"MZ" + bytes(58) + (64).to_bytes(4, "little") + b"PE\0\0"
                    z.writestr("sunshine.exe", pe + arch.to_bytes(2, "little") + commit.encode())
                    z.writestr("licenses/libvirtualgamepad/LICENSE", license_data)
                if valid:
                    policy.check_file(path, VERSION, COMMIT)
                else:
                    self.assertRaises(ValueError, policy.check_file, path, VERSION, COMMIT)

    def test_wrong_formula_source(self):
        path = next(self.root.glob("*/sunshine.rb"))
        path.write_text(f'url "https://github.com/SunshineStream/Sunshine.git",\nrevision: "{COMMIT}"\n'
                        f'tag: "v{VERSION}",\nversion "{VERSION}"\n')
        self.assertRaises(ValueError, policy.check_file, path, VERSION, COMMIT)

    def test_second_download_mutated(self):
        with patch.object(policy, "check_file") as check:
            manifest = policy.assemble(self.root, self.dest, VERSION, COMMIT)
            self.assertEqual(check.call_count, 42)
        self.image.write_bytes(b"mutated")
        self.assertRaises(ValueError, policy.assemble, self.root, self.dest.parent / "other", VERSION, COMMIT, manifest)

    def test_draft_size_state_digest_names_and_count(self):
        self.dest.mkdir()
        f = self.dest / policy.SUMS
        f.write_bytes(b"abc")
        item = dict(name=f.name, size=3, state="uploaded", digest="sha256:" + policy.digest(f))
        policy.check_uploaded([item], self.dest)
        for changes in (dict(size=4), dict(state="starter"), dict(name="other"), dict(digest=None)):
            self.assertRaises(ValueError, policy.check_uploaded, [item | changes], self.dest)
        for invalid in ([], [item, item]):
            self.assertRaises(ValueError, policy.check_uploaded, invalid, self.dest)

    def test_old_source_or_non_increasing_version(self):
        for version, head in ((VERSION, "c" * 40), ("0.0.4", COMMIT), ("0.0.5", COMMIT), ("00.0.7", COMMIT)):
            self.assertRaises(ValueError, policy.check_selection, version, COMMIT, head, "v0.0.5", False)
        policy.check_selection("0.0.10", COMMIT, COMMIT, "v0.0.9", False)
        policy.check_selection("0.0.4", COMMIT, "c" * 40, "v0.0.5", True)

    def test_diff_failure(self):
        self.assertTrue(policy.no_changes(0))
        self.assertFalse(policy.no_changes(1))
        self.assertRaises(ValueError, policy.no_changes, 128)

    def test_hold_excludes_only_verification(self):
        run = dict(event="workflow_dispatch", conclusion="failure", display_title="Verify Open VHF")
        self.assertFalse(policy.held([run]))
        self.assertTrue(policy.held([run | dict(display_title="Publish Open VHF")]))
        self.assertTrue(policy.held([run | dict(event="schedule")]))

    def test_verify_cannot_write(self):
        with patch.dict(os.environ, GITHUB_REF="refs/heads/master", VERIFY_ONLY="true"), patch.object(policy, "api") as api:
            self.assertRaises(ValueError, policy.publish, self.dest, VERSION, COMMIT)
            api.assert_not_called()

    def test_draft_failure_prevents_tag_and_publication(self):
        self.dest.mkdir()
        (self.dest / policy.SUMS).write_bytes(b"manifest")
        draft = dict(id=7, tag_name="v" + VERSION, target_commitish=COMMIT, draft=True, prerelease=False)
        with (patch.dict(os.environ, GITHUB_REF="refs/heads/master", VERIFY_ONLY="false"),
              patch.object(policy, "api", side_effect=[draft, draft, []]) as api,
              patch.object(policy, "upload") as upload, patch.object(policy, "recheck")):
            self.assertRaises(ValueError, policy.publish, self.dest, VERSION, COMMIT)
            self.assertEqual(upload.call_count, 1)
            self.assertEqual([c.args[0] for c in api.call_args_list], ["releases", "releases/7", "releases/7/assets?per_page=100"])

    def test_publish_rechecks_tag_assets_and_latest(self):
        self.dest.mkdir()
        asset = self.dest / policy.SUMS
        asset.write_text("manifest")
        draft = dict(id=7, tag_name="v" + VERSION, target_commitish=COMMIT, draft=True, prerelease=False)
        public = draft | {"draft": False}
        items = [dict(name=asset.name, size=asset.stat().st_size, state="uploaded", digest="sha256:" + policy.digest(asset))]
        previous = dict(id=2, tag_name="v0.0.5")
        target = {"object": {"sha": COMMIT}}
        replies = [previous, target, [], draft, draft, items, previous, target, [], {}, target, public,
                   public, items, public, target]
        with (patch.dict(os.environ, GITHUB_REF="refs/heads/master", VERIFY_ONLY="false", PREVIOUS_ID="2"),
              patch.object(policy, "api", side_effect=replies) as api, patch.object(policy, "upload") as upload,
              patch.object(policy, "record") as record):
            policy.publish(self.dest, VERSION, COMMIT)
            upload.assert_called_once_with(7, asset)
            self.assertEqual(api.call_count, len(replies))
            self.assertEqual(api.call_args_list[11].args[:3], ("releases/7", "--method", "PATCH"))
            record.assert_called_once()

    def test_branch_moves_before_write(self):
        with (patch.dict(os.environ, GITHUB_REF="refs/heads/master", VERIFY_ONLY="false", PREVIOUS_ID="2"),
              patch.object(policy, "api", side_effect=[dict(id=2, tag_name="v0.0.5"), {"object": {"sha": "b"*40}}]) as api):
            self.assertRaises(ValueError, policy.publish, self.dest, VERSION, COMMIT)
            self.assertEqual(api.call_count, 2)


if __name__ == "__main__":
    unittest.main()
