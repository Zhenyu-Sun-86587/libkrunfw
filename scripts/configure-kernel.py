#!/usr/bin/env python3
"""Configure a libkrunfw kernel and check optional profile requirements."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile


def requirements(paths):
    result = {}
    for path in paths:
        for line in path.read_text().splitlines():
            line = line.strip()
            setting = re.fullmatch(r"(CONFIG_[A-Za-z0-9_]+)=(.+)", line)
            disabled = re.fullmatch(r"# (CONFIG_[A-Za-z0-9_]+) is not set", line)
            if setting:
                key, value = setting.groups()
            elif disabled:
                key, value = disabled[1], "n"
            elif not line or line.startswith("#"):
                continue
            else:
                raise ValueError(f"{path}: invalid Kconfig setting {line!r}")
            result[key] = value
    return result


def configure(source, base, fragments, make):
    config = source / ".config"
    stamp = source / ".krunfw-config-inputs"
    fingerprint = hashlib.sha256()
    for item in [base, *fragments]:
        fingerprint.update(hashlib.sha256(item.read_bytes()).digest())
    key = fingerprint.hexdigest()
    expected = requirements(fragments)
    if config.is_file() and stamp.is_file():
        recorded = stamp.read_text().splitlines()
        if recorded == [key, hashlib.sha256(config.read_bytes()).hexdigest()]:
            return

    # Use a temporary .config for both merge and olddefconfig. A bad
    # fragment never replaces the last successfully configured kernel.
    with tempfile.TemporaryDirectory(prefix=".krunfw-config-", dir=source) as tmp:
        candidate = (Path(tmp) / ".config").resolve()
        env = dict(os.environ, KCONFIG_CONFIG=str(candidate))
        if fragments:
            subprocess.run(["sh", "scripts/kconfig/merge_config.sh", "-m", str(base),
                            *map(str, fragments)], cwd=source, env=env, check=True)
        else:
            candidate.write_bytes(base.read_bytes())
        subprocess.run([make, "olddefconfig"], cwd=source, env=env, check=True)
        actual = requirements([candidate])
        for name, wanted in expected.items():
            got = actual.get(name, "n")
            if got != wanted:
                raise ValueError(f"{name}: wanted {wanted}, olddefconfig selected {got}")
        candidate.replace(config)
        next_stamp = Path(tmp) / "stamp"
        next_stamp.write_text(key + "\n" + hashlib.sha256(config.read_bytes()).hexdigest() + "\n")
        next_stamp.replace(stamp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--make", default="make")
    parser.add_argument("source", type=Path)
    parser.add_argument("base", type=Path)
    parser.add_argument("fragments", type=Path, nargs="*")
    args = parser.parse_args()
    try:
        configure(args.source, args.base.resolve(), [p.resolve() for p in args.fragments], args.make)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")
