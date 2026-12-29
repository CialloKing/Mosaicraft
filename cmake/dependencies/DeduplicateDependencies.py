"""Share installed vcpkg files. Run via DeduplicateDependencies.cmake for locking."""

import argparse
from collections import defaultdict
import filecmp
import hashlib
import os
from pathlib import Path
import stat
import sys
import uuid


def is_link(info):
    # os.walk can descend into Windows junctions even with followlinks disabled.
    return stat.S_ISLNK(info.st_mode) or (
        os.name == "nt" and info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT
    )


def walk_error(error):
    raise error


def installed_files(root):
    # Intersect the manifests with a direct walk. Never follow a path supplied
    # by a package list or share vcpkg's mutable status and ownership records.
    owned, files = set(), set()
    for directory, dirs, names in os.walk(root, onerror=walk_error):
        folder = Path(directory)
        dirs[:] = [name for name in dirs if not is_link((folder / name).lstat())]
        if folder.parts[-2:] == ("vcpkg", "info"):
            for name in names:
                manifest = folder / name
                if not name.endswith(".list"):
                    continue
                info = manifest.lstat()
                if is_link(info) or not stat.S_ISREG(info.st_mode):
                    continue
                for line in manifest.read_text(encoding="utf-8").splitlines():
                    if line and not line.endswith("/"):
                        owned.add(folder.parent.parent / line)
        elif "vcpkg" not in folder.relative_to(root).parts:
            files.update(folder / name for name in names)
    return sorted(files & owned)


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            result.update(chunk)
    return result.digest()


def snapshot(info):
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_mode


def replace_copy(source, original, target, previous):
    # Link first, then atomically replace the directory entry. A locked file or
    # a volume without hard links must never leave a missing dependency.
    # Windows infers executable mode from the filename extension.
    temp = target.with_name(f".mcf-{uuid.uuid4().hex}{source.suffix}")
    os.link(source, temp)
    try:
        if snapshot(temp.lstat()) != snapshot(original) or snapshot(target.lstat()) != snapshot(previous):
            raise OSError(f"Dependency changed during comparison: {target}")
        os.replace(temp, target)
    finally:
        temp.unlink(missing_ok=True)


def candidates(root):
    groups = defaultdict(lambda: defaultdict(list))
    for path in installed_files(root):
        info = path.lstat()
        if is_link(info) or not stat.S_ISREG(info.st_mode) or not info.st_size or not info.st_ino:
            continue
        if os.name == "nt" and info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY:
            continue
        key = (info.st_dev, info.st_size, info.st_mode, info.st_uid, info.st_gid,
               getattr(info, "st_file_attributes", 0))
        groups[key][info.st_ino].append(path)

    return (copies for copies in groups.values() if len(copies) > 1)


def deduplicate(root, apply):
    count = saved = failed = 0
    for copies in candidates(root):
        # Reuse an existing group of links. Do not touch files with links
        # outside the installed payloads, e.g. a package staging directory.
        sources = {}
        for paths in sorted(copies.values(), key=len, reverse=True):
            path = paths[0]
            try:
                info = path.lstat()
                if info.st_nlink != len(paths):
                    continue
                key = digest(path)
                if key not in sources:
                    sources[key] = path, info
                    continue
                source, original = sources[key]
                if not filecmp.cmp(source, path, shallow=False):
                    continue
                if apply:
                    for target in paths:
                        replace_copy(source, original, target, info)
                count += len(paths)
                saved += info.st_size
            except OSError as error:
                if not failed:
                    print(f"Cannot share {path}: {error}", file=sys.stderr)
                failed += 1
    action = "Shared" if apply else "Can share"
    print(f"{action} {count} vcpkg paths, {saved} duplicate bytes ({saved / 2**30:.3f} GiB), {failed} errors")
    return int(bool(failed))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apply", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2] / "third_party" / "vcpkg_installed"
    if is_link(root.parent.lstat()) or is_link(root.lstat()):
        sys.exit("Expected a direct vcpkg installation directory")
    sys.exit(deduplicate(root, args.apply))
