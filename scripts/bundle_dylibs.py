#!/usr/bin/env python3
"""Recursively bundle all non-system (/opt/homebrew) dylibs into an .app's
Contents/Frameworks directory and rewrite Mach-O install names to
@executable_path/../Frameworks/ so the app runs on any Apple Silicon Mac
without Homebrew installed."""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
from collections import deque
from pathlib import Path


def otool_deps(binary: Path) -> list[str]:
    out = subprocess.check_output(["otool", "-L", str(binary)], text=True)
    deps: list[str] = []
    for line in out.splitlines()[1:]:
        path = line.strip().split(" (", 1)[0]
        if path.startswith("/opt/homebrew/") or path.startswith("@rpath/"):
            deps.append(path)
    return deps


def resolve_dep(dep: str, loader: Path) -> Path | None:
    if dep.startswith("/opt/homebrew/"):
        p = Path(dep)
        return p if p.exists() else None
    if dep.startswith("@rpath/"):
        name = dep[len("@rpath/"):]
        for cand in [
            loader.parent / name,
            Path("/opt/homebrew/lib") / name,
        ]:
            if cand.exists():
                return cand
    return None


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} <path/to/App.app>")
    app_dir = Path(sys.argv[1]).resolve()
    exe = app_dir / "Contents" / "MacOS" / "wa1_macos"
    fw_dir = app_dir / "Contents" / "Frameworks"
    fw_dir.mkdir(parents=True, exist_ok=True)

    # Map basename -> source real path
    bundled: dict[str, Path] = {}
    # Queue of (target_path_in_bundle, original_src_path)
    queue: deque[tuple[Path, Path]] = deque([(exe, exe)])

    # sdl2-compat dynamically dlopens libSDL3.0.dylib at runtime
    sdl3 = Path("/opt/homebrew/lib/libSDL3.0.dylib")
    if sdl3.exists():
        dst = fw_dir / sdl3.name
        shutil.copy2(sdl3.resolve(), dst)
        dst.chmod(dst.stat().st_mode | stat.S_IWUSR)
        bundled[sdl3.name] = sdl3.resolve()
        queue.append((dst, sdl3.resolve()))

    rewrites: list[tuple[Path, list[tuple[str, str]]]] = []

    while queue:
        target, orig = queue.popleft()
        changes: list[tuple[str, str]] = []
        for dep in otool_deps(target):
            resolved = resolve_dep(dep, orig)
            if not resolved:
                continue
            dep_name = Path(dep).name
            if dep_name not in bundled:
                dst = fw_dir / dep_name
                shutil.copy2(resolved.resolve(), dst)
                dst.chmod(dst.stat().st_mode | stat.S_IWUSR)
                bundled[dep_name] = resolved.resolve()
                queue.append((dst, resolved.resolve()))
            new_ref = f"@executable_path/../Frameworks/{dep_name}"
            if dep != new_ref:
                changes.append((dep, new_ref))
        rewrites.append((target, changes))

    # Apply install_name_tool rewrites
    for name in bundled:
        dst = fw_dir / name
        subprocess.run(
            ["install_name_tool", "-id", f"@executable_path/../Frameworks/{name}", str(dst)],
            check=True,
            stderr=subprocess.DEVNULL,
        )
    for target, changes in rewrites:
        if not changes:
            continue
        cmd = ["install_name_tool"]
        for old, new in changes:
            cmd += ["-change", old, new]
        cmd.append(str(target))
        subprocess.run(cmd, check=True, stderr=subprocess.DEVNULL)

    print(f"Bundled {len(bundled)} dylibs into {fw_dir}")


if __name__ == "__main__":
    main()
