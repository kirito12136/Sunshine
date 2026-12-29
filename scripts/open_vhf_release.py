# SPDX-License-Identifier: GPL-3.0-only
"""Open VHF release policy. Only publish() requires a write token."""

import hashlib
from http.client import HTTPSConnection
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
from urllib.parse import quote
import zipfile

REPO = "kirito12136/Sunshine"
SUMS = "SHA256SUMS.txt"
LICENSE_HASH = "ea02dadd8f31a1323ebcf741f24af3b4b8a5c7123fe8ca370c8374f1e7c6a516"


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def version_tuple(value):
    require(re.fullmatch(r"(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)", value), "Invalid version")
    return tuple(map(int, value.split(".")))


def check_selection(version, sha, head, latest, verify):
    require(re.fullmatch("[0-9a-f]{40}", sha), "Expected a full commit ID")
    current = version_tuple(version)
    require(latest.startswith("v"), "Expected a stable vMAJOR.MINOR.PATCH tag")
    previous = version_tuple(latest[1:])
    if not verify:
        require(sha == head, "Publication requires the current open-vhf HEAD")
        require(current > previous, "Version must advance beyond Latest")


def layouts(v):
    """One explicit set per producer, including debug and source assets."""
    version_tuple(v)
    win = f"Sunshine-Open-VHF-{v}-Windows-x64"
    result = {
        "build-open-vhf-windows-x64": {win + ".msi", win + ".zip"},
        "build-Windows-ARM64": {"Sunshine-Windows-ARM64-" + suffix for suffix in
                               ("installer.msi", "lite.zip", "debuginfo.7z")},
        "build-Archlinux": {f"sunshine-{v}-1-x86_64.pkg.tar.zst", "sunshine.pkg.tar.gz"},
        "build-FreeBSD-amd64": {"Sunshine-FreeBSD-15.1-amd64.pkg"},
        "build-Homebrew-formula": {"sunshine.rb"},
    }
    for arch in ("arm64", "x86_64"):
        result[f"build-macOS-{arch}"] = {f"Sunshine-macOS-{arch}.dmg"}
    for arch in ("x86_64", "aarch64"):
        result[f"build-Linux-AppImage-{arch}"] = {f"Sunshine_{v}_{arch}.AppImage"}
        result[f"build-Alpine-{arch}"] = {f"sunshine_{v}_alpine3.24_{arch}.apk"}
        result[f"build-Linux-Flatpak-{arch}"] = {f"sunshine_{arch}.flatpak", f"sunshine_debug_{arch}.flatpak"}
        releases = {f"fedora-{i}": f"fc{i}" for i in range(43, 47)}
        releases.update({"opensuse-leap-16": "suse.lp160", "opensuse-tumbleweed": "suse.tw"})
        for distro, suffix in releases.items():
            result[f"build-RPM-{distro}-{arch}"] = {f"Sunshine-{v}-1.{suffix}.{arch}.rpm"}
    result["build-Linux-Flatpak-x86_64"].add("flathub.tar.gz")
    for arch in ("amd64", "arm64"):
        targets = {"debian-trixie": "debiantrixie"}
        for ubuntu in ("22.04", "24.04", "26.04", "26.10"):
            targets["ubuntu-" + ubuntu.replace(".", "-")] = "ubuntu" + ubuntu
        for target, suffix in targets.items():
            result[f"build-DEB-{target}-{arch}"] = {f"sunshine_{v}-1+{suffix}_{arch}.deb"}
    return result


def inventory(root, version):
    expected = layouts(version)
    require(not root.is_symlink() and {p.name for p in root.iterdir()} == set(expected), "Wrong producer set")
    files = {}
    for group, names in expected.items():
        folder = root / group
        require(folder.is_dir() and not folder.is_symlink(), f"Invalid artifact: {group}")
        require({p.name for p in folder.iterdir()} == names, f"Unexpected or missing files in {group}")
        for name in names:
            path = folder / name
            require(name not in files and not path.is_symlink() and path.is_file() and path.stat().st_size,
                    f"Duplicate, invalid or empty package: {name}")
            files[name] = path
    return files


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def pe_machine(executable):
    require(executable.startswith(b"MZ"), "Missing DOS header")
    pe = int.from_bytes(executable[60:64], "little")
    require(executable[pe:pe+4] == b"PE\0\0", "Bad PE header")
    return int.from_bytes(executable[pe+4:pe+6], "little")


def unique_member(items, suffix):
    found = [i for i in items if i == suffix or i.endswith("/" + suffix)]
    require(len(found) == 1, f"Expected exactly one {suffix}")
    return found[0]


def check_zip(path, sha):
    with zipfile.ZipFile(path) as archive:
        exe = unique_member(archive.namelist(), "sunshine.exe")
        license_path = unique_member(archive.namelist(), "licenses/libvirtualgamepad/LICENSE")
        require(archive.getinfo(exe).file_size <= 512 * 1024**2 and
                archive.getinfo(license_path).file_size < 65536, "Unexpected ZIP member size")
        binary = archive.read(exe)
        expected = 0xaa64 if "ARM64" in path.name else 0x8664
        require(pe_machine(binary) == expected and sha.encode() in binary, f"Wrong Windows build: {path.name}")
        license_data = archive.read(license_path).replace(b"\r\n", b"\n")
        require(hashlib.sha256(license_data).hexdigest() == LICENSE_HASH, "Incorrect SDK license")


def check_source(path, version, sha):
    if path.name == "sunshine.rb":
        formula = path.read_text()
        for key, value in (("url", f"https://github.com/{REPO}.git"), ("revision:", sha),
                           ("tag:", "v" + version), ("version", version)):
            require(re.search(r'^\s*' + key + r'\s+"' + re.escape(value) + r'",?\s*$', formula, re.M),
                    f"Wrong Homebrew {key}")
        return
    member = "PKGBUILD" if path.name == "sunshine.pkg.tar.gz" else "dev.lizardbyte.app.Sunshine.yml"
    with tarfile.open(path, "r:gz") as archive:
        info = archive.getmember(unique_member(archive.getnames(), member))
        require(info.isfile() and 0 < info.size < 1024**2, "Invalid source manifest")
        data = archive.extractfile(info).read().decode()
        require(sha in data and version in data and REPO in data, f"Wrong source metadata: {path.name}")


def check_unix_package(path, version):
    """Read one metadata member with GNU tar without installing or extracting to disk."""
    if path.suffix == ".pkg":
        raw = subprocess.check_output(["tar", "--zstd", "-xOf", path, "+COMPACT_MANIFEST"], timeout=60)
        metadata = json.loads(raw)
        require((metadata["name"], metadata["version"], metadata["abi"]) ==
                ("Sunshine", version, "FreeBSD:15:amd64"), "Incorrect FreeBSD metadata")
        return
    if path.suffix == ".apk":
        flags = ["--gzip", "--ignore-zeros", "--warning=no-unknown-keyword"]
        arch = "aarch64" if "aarch64" in path.name else "x86_64"
        revision = "-r0"
    else:
        flags = ["--zstd"]
        arch = "x86_64"
        revision = "-1"
    data = subprocess.check_output(["tar", *flags, "-xOf", path, ".PKGINFO"], text=True, timeout=60)
    for key, value in (("pkgname", "sunshine"), ("arch", arch), ("pkgver", version + revision)):
        require(re.findall(r"^" + key + r" = (.+)$", data, re.M) == [value], f"Incorrect {key} in {path.name}")


def check_file(path, version, sha):
    """Parse formats only in the read-only job. Never install or run packages here."""
    with path.open("rb") as stream:
        header = stream.read(64)
        if path.suffix == ".AppImage":
            arch = 183 if "aarch64" in path.name else 62
            require(header[:6] == b"\x7fELF\x02\x01" and header[8:11] == b"AI\x02"
                    and int.from_bytes(header[18:20], "little") == arch, f"Wrong AppImage: {path.name}")
        elif path.suffix == ".zip":
            check_zip(path, sha)
        elif path.suffix == ".dmg":
            stream.seek(-512, 2)
            require(stream.read(4) == b"koly", "Bad DMG trailer")
        elif path.suffix in (".apk", ".zst", ".pkg"):
            check_unix_package(path, version)
        elif path.suffix == ".deb":
            fields = [subprocess.check_output(["dpkg-deb", "-f", path, key], text=True).strip()
                      for key in ("Package", "Version", "Architecture")]
            require("_".join(fields) + ".deb" == path.name, "DEB identity mismatch")
        elif path.suffix in (".gz", ".rb"):
            check_source(path, version, sha)
        else:
            magic = {".msi": b"\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1", ".7z": b"7z\xbc\xaf\x27\x1c",
                     ".rpm": b"\xed\xab\xee\xdb"}
            if path.suffix in magic:
                require(header.startswith(magic[path.suffix]), f"Bad header: {path.name}")
            elif path.suffix == ".flatpak":
                arch = "aarch64" if "aarch64" in path.name else "x86_64"
                kind = "runtime/dev.lizardbyte.app.Sunshine.Debug" if "_debug_" in path.name else "app/dev.lizardbyte.app.Sunshine"
                require(header.startswith(b"flatpak\0") and f"{kind}/{arch}/".encode() in header + stream.read(128),
                        "Wrong Flatpak identity")
            else:
                raise ValueError("Unknown package format")


def assemble(root, dest, version, sha, expected=None):
    files = inventory(root, version)
    dest.mkdir()
    for name, path in sorted(files.items()):
        if expected is None:
            check_file(path, version, sha)
        shutil.copyfile(path, dest / name)
    sums = dest / SUMS
    sums.write_text("".join(f"{digest(dest / name)}  {name}\n" for name in sorted(files)))
    actual = digest(sums)
    require(expected is None or expected == actual, "Assets differ from read-only verification")
    return actual


def check_uploaded(assets, dest):
    require(len(assets) == len(list(dest.iterdir())), "Unexpected number of assets")
    by_name = {asset["name"]: asset for asset in assets}
    require(set(by_name) == {p.name for p in dest.iterdir()}, "Unexpected asset names")
    for path in dest.iterdir():
        item = by_name[path.name]
        require(item["state"] == "uploaded" and item["size"] == path.stat().st_size and
                item["digest"] == "sha256:" + digest(path), f"Asset mismatch: {path.name}")


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def api(route, *args):
    return json.loads(run("gh", "api", f"repos/{REPO}/{route}", *args))


def record(message, **outputs):
    print(message)
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
        print(message, file=summary)
    with open(os.environ["GITHUB_OUTPUT"], "a") as stream:
        for key, value in outputs.items():
            print(f"{key}={value}", file=stream)


def no_changes(status):
    require(status in (0, 1), f"git diff failed with status {status}")
    return status == 0


def held(runs):
    return any(r["conclusion"] not in ("success", "skipped", "neutral") and
               (r["event"] == "schedule" or r["display_title"] != "Verify Open VHF") for r in runs)


def free_tag(tag):
    refs = api(f"git/matching-refs/tags/{tag}")
    require(isinstance(refs, list) and not any(x["ref"] == f"refs/tags/{tag}" for x in refs),
            "Tag already exists. Inspect it before retrying.")


def plan():
    head = run("git", "rev-parse", "HEAD")
    latest = api("releases/latest")
    tag = latest["tag_name"]
    require(tag.startswith("v"), "Latest must point at a stable version")
    major, minor, patch = version_tuple(tag[1:])
    manual = os.environ["GITHUB_EVENT_NAME"] == "workflow_dispatch"
    verify = manual and os.environ["VERIFY_ONLY"] == "true"
    version = os.environ["MANUAL_VERSION"] if manual else f"{major}.{minor}.{patch+1}"
    sha = os.environ["MANUAL_SHA"] if manual else head
    check_selection(version, sha, head, tag, verify)
    run("git", "merge-base", "--is-ancestor", sha, head)
    run("git", "cat-file", "-e", f"{sha}:src/platform/windows/open_vhf_input.cpp")
    if not verify:
        previous = run("git", "rev-parse", "--verify", f"refs/tags/{tag}^{{commit}}")
        run("git", "merge-base", "--is-ancestor", previous, head)
        if not manual:
            status = subprocess.run(["git", "diff", "--quiet", previous, head, "--"]).returncode
            if no_changes(status):
                record(f"No changes since {tag}.", state="no_changes")
                return
            require(latest["published_at"], "Latest lacks a publication time")
            pages = api("actions/workflows/release-open-vhf.yml/runs", "--paginate", "--slurp",
                        "--method", "GET", "-f", "branch=master", "-f", "status=completed",
                        "-f", "per_page=100", "-f", "created=>=" + latest["published_at"])
            require(pages and sum(len(p["workflow_runs"]) for p in pages) == pages[0]["total_count"],
                    "Incomplete release history")
            if held(r for page in pages for r in page["workflow_runs"]):
                record("Publishing held after a failed publication. Review before manual recovery.", state="blocked")
                raise ValueError("Automatic publishing is on hold")
        free_tag("v" + version)
    record(f"Selected v{version} from open-vhf {sha} (verify_only={verify}).",
           state="selected", version=version, source_sha=sha, previous_id=latest["id"])


def recheck(version, sha):
    latest = api("releases/latest")
    require(str(latest["id"]) == os.environ["PREVIOUS_ID"], "Latest changed while building")
    check_selection(version, sha, api("git/ref/heads/open-vhf")["object"]["sha"], latest["tag_name"], False)
    free_tag("v" + version)


def read_back(draft, dest, tag, sha):
    info = api(f"releases/{draft['id']}")
    require(info["tag_name"] == tag and info["target_commitish"] == sha and not info["prerelease"],
            "Unexpected release identity")
    check_uploaded(api(f"releases/{draft['id']}/assets?per_page=100"), dest)
    return info


def upload(release_id, path):
    require(type(release_id) is int and release_id > 0, "Bad release ID")
    # Use a fixed host and never forward credentials across a redirect.
    client = HTTPSConnection("uploads.github.com", timeout=300)
    try:
        with path.open("rb") as stream:
            client.request("POST", f"/repos/{REPO}/releases/{release_id}/assets?name={quote(path.name)}",
                           body=stream, headers={"Authorization": "Bearer " + os.environ["GH_TOKEN"],
                                                 "Content-Length": str(path.stat().st_size),
                                                 "User-Agent": "open-vhf-release",
                                                 "Content-Type": "application/octet-stream"})
            response = client.getresponse()
            require(response.status == 201, f"Upload failed for {path.name}: HTTP {response.status}")
    finally:
        client.close()


def publish(dest, version, sha):
    require(os.environ["GITHUB_REF"] == "refs/heads/master" and os.environ["VERIFY_ONLY"] == "false",
            "Publication disabled")
    tag = "v" + version
    recheck(version, sha)
    notes = (f"Sunshine Open VHF {tag} from {REPO}@{sha}. Windows x64/ARM64 MSI and ZIP, "
             "macOS arm64/Intel DMG, Linux packages (including AppImage) and FreeBSD amd64. "
             "Windows packages may be unsigned. macOS uses ad hoc signing without notarization. "
             "Open VHF requires a separately trusted, signed Windows driver matching the host architecture "
             "and libvirtualgamepad protocol 2. Keep signature enforcement enabled. "
             f"Check {SUMS} for SHA-256 hashes of all downloads.")
    draft = api("releases", "--method", "POST", "-f", "tag_name=" + tag, "-f", "target_commitish=" + sha,
                "-f", "name=" + version, "-f", "body=" + notes, "-F", "draft=true")
    require(draft["draft"] and draft["tag_name"] == tag, "Unexpected draft")
    # Address this exact draft by ID. Do not overwrite any existing upload or retry a write blindly.
    for path in sorted(dest.iterdir()):
        upload(draft["id"], path)
    require(read_back(draft, dest, tag, sha)["draft"], "Draft was published externally")
    recheck(version, sha)
    # Reserve the exact tag only after every upload has been verified.
    api("git/refs", "--method", "POST", "-f", "ref=refs/tags/" + tag, "-f", "sha=" + sha)
    require(api("git/ref/tags/" + tag)["object"]["sha"] == sha, "Wrong tag target")
    api(f"releases/{draft['id']}", "--method", "PATCH", "-F", "draft=false", "-f", "make_latest=true")
    require(not read_back(draft, dest, tag, sha)["draft"] and api("releases/latest")["id"] == draft["id"]
            and api("git/ref/tags/" + tag)["object"]["sha"] == sha, "Check published release manually")
    record(f"Published and rechecked {tag} ({sha}).")


def main(mode):
    require(os.environ["GITHUB_REPOSITORY"] == REPO, "Wrong repository")
    if mode == "plan":
        plan()
        return
    require(mode in ("verify", "publish"), "Unknown mode")
    sha, version = os.environ["SOURCE_SHA"], os.environ["RELEASE_VERSION"]
    require(re.fullmatch("[0-9a-f]{40}", sha), "Invalid source")
    dest = Path("release-assets")
    expected = os.environ["EXPECTED_SUMS"] if mode == "publish" else None
    manifest = assemble(Path("downloaded-packages"), dest, version, sha, expected)
    record(f"Verified {len(list(dest.iterdir())) - 1} packages for {sha}. SHA256SUMS.txt: {manifest}",
           manifest=manifest)
    if mode == "publish":
        publish(dest, version, sha)


if __name__ == "__main__":
    main(sys.argv[1])
