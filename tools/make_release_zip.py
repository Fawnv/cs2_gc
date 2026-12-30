r"""Pack a release archive (zip / tar.gz) for GitHub Releases.

    python tools/make_release_zip.py --exe release/cs2_gc.exe             (Windows zip)
    python tools/make_release_zip.py --bin release_linux/cs2_gc_launcher   (Linux tar.gz + zip)
    python tools/make_release_zip.py --all                                (both)

Only the binaries come from the build. Everything else comes from the source tree (the public copy
CS2_GC_Public when there is one, where the paths are the default Steam ones, else this repo): scripts,
LICENSE, README.md, the editor page and example data files (config.txt, inventory.txt, etc.).
A public export must still match its validated export manifest; old exports must be regenerated.
"""
import argparse
import datetime
import hashlib
import io
import json
import os
import stat
import subprocess
import sys
import tarfile
import time
import zipfile
from contextlib import contextmanager, nullcontext
from pathlib import Path


MARKER = ".cs2gc_public"
TEMP_PREFIX = ".cs2gc-export-"
PRESERVED = {".git", ".github", "build", "build_linux", "release", "release_linux", "dist", "_data"}

DATA_FILES = ["config.txt", "inventory.txt", "items_extra.txt", "price_sheet.txt"]
ROOT_FILES_WIN = ["run_cs2_gc.cmd", "cleanup_cs2_folder.cmd", "open_editor.cmd", "LICENSE", "README.md"]
ROOT_FILES_LINUX = ["run_cs2_gc.sh", "cleanup_cs2_folder.sh", "LICENSE", "README.md"]


def redirected(path):
    return path.is_symlink() or getattr(path, "is_junction", lambda: False)()


def export_lock_path(source):
    root = Path(source).resolve()
    return root.parent / (TEMP_PREFIX + root.name + ".lock")


@contextmanager
def export_lock(source):
    lock = export_lock_path(source)
    try:
        lock.mkdir()
    except FileExistsError:
        sys.exit(f"public export is busy or was interrupted; inspect {lock}")
    try:
        yield lock
    finally:
        # A failed rollback leaves its recovery copy and lock in place.
        if not any(lock.iterdir()):
            lock.rmdir()


def export_manifest(source):
    root = Path(source)
    if not root.is_dir() or redirected(root):
        sys.exit(f"not a regular public export directory: {root}")
    files = {}

    def fail(error):
        raise error

    for folder, dirs, names in os.walk(root, onerror=fail):
        directory = Path(folder)
        if directory == root:
            dirs[:] = [d for d in dirs if d.casefold() not in PRESERVED]
            names = [name for name in names if name.casefold() not in PRESERVED]
        for name in dirs + names:
            if redirected(directory / name):
                sys.exit(f"redirected path in public export: {directory / name}")
        for name in names:
            path = directory / name
            if directory == root and name == MARKER:
                continue
            if not path.is_file():
                sys.exit(f"not a regular export file: {path}")
            files[path.relative_to(root).as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
    return {"version": 2, "files": files}


def require_verified_export(source):
    marker = Path(source) / MARKER
    try:
        if not marker.is_file() or redirected(marker):
            raise ValueError("invalid marker")
        manifest = json.loads(marker.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        sys.exit(f"unverified or legacy public export: {source}; rerun export_public.py")
    if manifest != export_manifest(source):
        sys.exit(f"public export has changed since validation: {source}; rerun export_public.py")


def is_pending_export(source):
    return any(part.startswith(TEMP_PREFIX) for part in Path(source).resolve().parts)


def is_elf_binary(path):
    if not os.path.isfile(path):
        return False
    with open(path, "rb") as f:
        return f.read(4) == b"\x7fELF"


def physgun_entries(source, release):
    entries = []
    for mod in ("physgun", "prop_menu"):
        project = Path(source) / "examples" / "mods" / mod
        prefix = f"release/cs2_gc/mods/{mod}"
        for name in ("mod.json", "panorama.txt", "README.md"):
            entries.append((f"{prefix}/{name}", project / name))
        for directory in ("files", "panorama"):
            paths = sorted(path for path in (project / directory).rglob("*") if path.is_file())
            if not paths:
                sys.exit(f"[Windows] missing Physgun release assets: {project / directory}")
            entries.extend((f"{prefix}/{path.relative_to(project).as_posix()}", path) for path in paths)

    for name in ("physgun.dll", "csforge_api.dll"):
        dest = f"cs2_gc/native_mods/{name}"
        entries.append((f"release/{dest}", Path(release) / dest))
    for name in ("make_physgun_weapon.py", "weapon_editor.py", "weapon_model.py", "make_music_mod.py",
                 "make_skin_mod.py", "mesh_inputs.py", "mod_manifest.py", "source2.py",
                 "gen_invedit_catalog.py", "vpk_extract.py"):
        entries.append((f"tools/{name}", Path(source) / "tools" / name))
    for _, path in entries:
        if not path.is_file():
            sys.exit(f"[Windows] missing Physgun release file: {path}")
    return entries


def pack_windows(repo, source, exe_path, out_dir, base_name, commit, with_physgun=False):
    missing = [p for p in ROOT_FILES_WIN + [os.path.join("examples", f) for f in DATA_FILES] + ["editor"]
               if not os.path.exists(os.path.join(source, p))]
    if missing or not os.path.isfile(exe_path):
        sys.exit(f"[Windows] missing: {', '.join(missing) or exe_path}")

    name = base_name or f"cs2_gc-{datetime.date.today().isoformat()}-{commit}"
    zip_path = os.path.join(out_dir, name + ".zip")

    entries = []  # (inside_path, full_path_on_disk)
    for f in ROOT_FILES_WIN:
        entries.append((f, os.path.join(source, f)))
    api_reference = Path(source) / "CSForge_API.md"
    if api_reference.is_file():
        entries.append((api_reference.name, api_reference))
    readme_path = os.path.join(repo, "tools", "release_readme.txt")
    if os.path.exists(readme_path):
        entries.append(("README.txt", readme_path))
    entries.append(("release/cs2_gc.exe", exe_path))
    release = os.path.dirname(exe_path)
    gui = os.path.join(release, 'cs2_gc_launcher.exe')
    if os.path.isfile(gui):
        entries.append(('release/cs2_gc_launcher.exe', gui))
        bundle = os.path.join(release, 'tools', 'gc_tools')
        if os.path.isfile(os.path.join(bundle, 'gc_tools.exe')):
            for root, _, files in os.walk(bundle):
                for filename in sorted(files):
                    path = os.path.join(root, filename)
                    entries.append(('release/' + os.path.relpath(path, release).replace(os.sep, '/'), path))
        else:
            print('[Windows] No editor bundle. Run python tools/build_gui_tools.py for standalone tools.')
    for f in DATA_FILES:
        entries.append((f"release/cs2_gc/{f}", os.path.join(source, "examples", f)))

    builtin = os.path.join(source, "mods")
    if os.path.isdir(builtin):
        for root, _, files in os.walk(builtin):
            for f in sorted(files):
                path = os.path.join(root, f)
                entries.append(("release/cs2_gc/mods/" + os.path.relpath(path, builtin).replace(os.sep, "/"), path))

    editor = os.path.join(source, "editor")
    for root, _, files in os.walk(editor):
        for f in sorted(files):
            path = os.path.join(root, f)
            entries.append(("release/cs2_gc/editor/" + os.path.relpath(path, editor).replace(os.sep, "/"), path))

    native_test = os.path.join(release, "cs2_gc", "native_mods", "hello_native_mod.dll")
    if os.path.isfile(native_test):
        entries.append(("release/cs2_gc/native_mods/hello_native_mod.dll", native_test))
    if with_physgun:
        entries.extend(physgun_entries(source, release))

    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for inside, path in entries:
            data = open(path, "rb").read()
            if inside.endswith((".cmd", ".txt")) and not inside.startswith(("release/cs2_gc/editor/", "release/cs2_gc/mods/", "release/tools/")):
                # Notepad and cmd.exe want CRLF
                data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
            z.writestr(f"{name}/{inside}", data)

    print(f"Windows: {zip_path} ({len(entries)} files, {os.path.getsize(zip_path) / 1e6:.1f} MB)")
    return zip_path


def pack_linux(repo, source, bin_path, out_dir, base_name, commit, formats=("tar.gz", "zip")):
    missing = [p for p in ROOT_FILES_LINUX + [os.path.join("examples", f) for f in DATA_FILES] + ["editor"]
               if not os.path.exists(os.path.join(source, p))]
    if missing or not os.path.isfile(bin_path):
        sys.exit(f"[Linux] missing: {', '.join(missing) or bin_path}")

    default_name = f"cs2_gc-{datetime.date.today().isoformat()}-{commit}-linux-x64"
    name = (base_name + "-linux-x64") if base_name else default_name

    entries = []  # (inside_path, file_data, is_executable)
    for f in ROOT_FILES_LINUX:
        data = open(os.path.join(source, f), "rb").read()
        is_exec = f.endswith(".sh")
        if is_exec or f.endswith(".md"):
            data = data.replace(b"\r\n", b"\n")
        entries.append((f, data, is_exec))

    readme_path = os.path.join(repo, "tools", "release_readme_linux.txt")
    if not os.path.exists(readme_path):
        readme_path = os.path.join(repo, "tools", "release_readme.txt")
    if os.path.exists(readme_path):
        readme_data = open(readme_path, "rb").read().replace(b"\r\n", b"\n")
        entries.append(("README.txt", readme_data, False))

    bin_data = open(bin_path, "rb").read()
    entries.append(("release_linux/cs2_gc_launcher", bin_data, True))

    for f in DATA_FILES:
        data = open(os.path.join(source, "examples", f), "rb").read().replace(b"\r\n", b"\n")
        entries.append((f"release_linux/cs2_gc/{f}", data, False))

    builtin = os.path.join(source, "mods")
    if os.path.isdir(builtin):
        for root, _, files in os.walk(builtin):
            for f in sorted(files):
                path = os.path.join(root, f)
                data = open(path, "rb").read()
                rel = os.path.relpath(path, builtin).replace(os.sep, "/")
                entries.append((f"release_linux/cs2_gc/mods/{rel}", data, False))

    editor = os.path.join(source, "editor")
    for root, _, files in os.walk(editor):
        for f in sorted(files):
            path = os.path.join(root, f)
            data = open(path, "rb").read()
            rel = os.path.relpath(path, editor).replace(os.sep, "/")
            entries.append((f"release_linux/cs2_gc/editor/{rel}", data, False))

    results = []
    if "tar.gz" in formats:
        tar_path = os.path.join(out_dir, name + ".tar.gz")
        now = int(time.time())
        with tarfile.open(tar_path, "w:gz", compresslevel=9) as tar:
            for inside, data, is_exec in entries:
                ti = tarfile.TarInfo(name=f"{name}/{inside}")
                ti.size = len(data)
                ti.mtime = now
                ti.mode = 0o755 if is_exec else 0o644
                tar.addfile(ti, io.BytesIO(data))
        print(f"Linux (tar.gz): {tar_path} ({len(entries)} files, {os.path.getsize(tar_path) / 1e6:.1f} MB)")
        results.append(tar_path)

    if "zip" in formats:
        zip_path = os.path.join(out_dir, name + ".zip")
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            now_tuple = datetime.datetime.now().timetuple()[:6]
            for inside, data, is_exec in entries:
                zi = zipfile.ZipInfo(f"{name}/{inside}", now_tuple)
                zi.compress_type = zipfile.ZIP_DEFLATED
                # Store POSIX file permissions in the external attributes
                mode = (stat.S_IFREG | 0o755) if is_exec else (stat.S_IFREG | 0o644)
                zi.external_attr = mode << 16
                z.writestr(zi, data)
        print(f"Linux (zip):    {zip_path} ({len(entries)} files, {os.path.getsize(zip_path) / 1e6:.1f} MB)")
        results.append(zip_path)

    return results


def main():
    repo = subprocess.check_output(["git", "rev-parse", "--show-toplevel"], text=True).strip()
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", help="cs2_gc.exe of a Windows Release build (or ELF binary)")
    parser.add_argument("--bin", "--launcher", dest="launcher", help="cs2_gc_launcher of a Linux Release build")
    parser.add_argument("--target", choices=["windows", "linux", "all", "auto"], default="auto")
    public = os.path.join(repo, "CS2_GC_Public")
    parser.add_argument("--source", help="source directory (default: validated public export, else this repo)")
    parser.add_argument("--out", default=os.path.join(repo, "dist"))
    parser.add_argument("--name", help="archive base name (default cs2_gc-<date>-<commit>)")
    parser.add_argument("--format", choices=["zip", "tar.gz", "both"], default="both",
                        help="Linux archive format (default: both)")
    parser.add_argument("--all", action="store_true", help="build both Windows and Linux release archives")
    parser.add_argument("--with-physgun", action="store_true",
                        help="include Physgun, Prop Spawn Menu and their built DLLs in the Windows ZIP")
    args = parser.parse_args()

    # Do not silently fall back to the private repo while a public export is pending.
    source = os.path.abspath(args.source or (
        public if os.path.lexists(public) or os.path.lexists(export_lock_path(public)) else repo))
    if is_pending_export(source):
        sys.exit(f"refusing to package a staged export or its recovery copy: {source}")
    verified = (Path(public).resolve() == Path(source).resolve()
                or os.path.lexists(Path(source) / MARKER)
                or os.path.lexists(export_lock_path(source)))
    out_dir = os.path.abspath(args.out)
    guard = export_lock(source) if verified else nullcontext()
    with guard:
        if verified:
            require_verified_export(source)
        package(args, repo, source, out_dir)


def package(args, repo, source, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    commit = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"], cwd=repo, text=True).strip()

    # Determine what to build
    build_win = False
    build_linux = False

    exe = args.exe
    launcher = args.launcher

    if args.all or args.target == "all":
        build_win = True
        build_linux = True
    elif args.target == "windows":
        build_win = True
    elif args.target == "linux":
        build_linux = True
    elif launcher:
        build_linux = True
    elif exe:
        if is_elf_binary(exe):
            launcher = exe
            build_linux = True
        else:
            build_win = True
    else:
        # Auto-detect from default paths
        default_exe = os.path.join(repo, "release", "cs2_gc.exe")
        default_linux = os.path.join(repo, "release_linux", "cs2_gc_launcher")
        if os.path.isfile(default_exe):
            exe = default_exe
            build_win = True
        if os.path.isfile(default_linux):
            launcher = default_linux
            build_linux = True

    if not build_win and not build_linux:
        sys.exit("No build binaries found or specified. Pass --exe <path> or --bin <path>.")
    if args.with_physgun and not build_win:
        sys.exit("--with-physgun requires a Windows release")

    if build_win:
        if not exe:
            exe = os.path.join(repo, "release", "cs2_gc.exe")
        pack_windows(repo, source, exe, out_dir, args.name, commit, args.with_physgun)

    if build_linux:
        if not launcher:
            launcher = os.path.join(repo, "release_linux", "cs2_gc_launcher")
        linux_formats = ["tar.gz", "zip"] if args.format == "both" else [args.format]
        pack_linux(repo, source, launcher, out_dir, args.name, commit, formats=linux_formats)


if __name__ == "__main__":
    main()
