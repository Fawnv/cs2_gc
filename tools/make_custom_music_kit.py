"""Build a standalone CSForge music kit from a local audio file.

The template supplies Source 2 event settings and slot lengths. Every audio
stream comes from the input track. No Workshop Tools are required.
"""
import argparse
import json
import math
import re
import struct
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageOps

from make_music_mod import (
    Kit, Track, add_kit_item, build_vsnd, cs2_running, cut, default_data, load_starts,
)
from make_skin_mod import encode_icon
from mod_manifest import write_manifest
from source2 import KV3, Resource, build_rerl, read_rerl
from vpk_extract import read_file, read_tree


MANIFEST_PATH = "soundevents/soundevents_manifest.vrman_c"


def event_bank_path(name):
    return f"soundevents/music/{name}/game_sounds_music.vsndevts"


def manifest_groups(data):
    """Source 2 relative array of relative arrays of NUL-terminated paths."""
    offset, count = struct.unpack_from("<II", data)
    groups = []
    for i in range(count):
        pos = offset + i * 8
        rel, length = struct.unpack_from("<II", data, pos)
        paths = []
        for field in range(pos + rel, pos + rel + length * 4, 4):
            start = field + struct.unpack_from("<I", data, field)[0]
            paths.append(data[start:data.index(0, start)].decode("utf-8"))
        groups.append(paths)
    return groups


def encode_manifest_groups(groups):
    data = bytearray(struct.pack("<II", 8, len(groups)))
    data.extend(bytes(8 * len(groups)))
    for index, paths in enumerate(groups):
        pos = 8 + index * 8
        data.extend(bytes(-len(data) % 4))
        start = len(data)
        struct.pack_into("<II", data, pos, start - pos, len(paths))
        data.extend(bytes(4 * len(paths)))
        for i, path in enumerate(paths):
            field = start + i * 4
            struct.pack_into("<I", data, field, len(data) - field)
            data.extend(path.encode("utf-8") + b"\0")
    return data


def extend_manifest(blob, template_path, new_path):
    manifest = Resource.parse(blob)
    groups = manifest_groups(manifest.block("DATA"))
    group = next((paths for paths in groups if template_path in paths), None)
    if group is None:
        raise ValueError(f"{template_path} is missing from {MANIFEST_PATH}")
    if any(new_path in paths for paths in groups):
        raise ValueError(f"{new_path} already occurs in {MANIFEST_PATH}")
    group.append(new_path)
    refs = [path for _, path in read_rerl(manifest.block("RERL"))]
    manifest.set_block("RERL", build_rerl([*refs, new_path], 16 + 12 * len(manifest.blocks)))
    manifest.set_block("DATA", encode_manifest_groups(groups))
    return manifest.build()


def make_event_bank(blob, template, name, durations):
    bank = Resource.parse(blob)
    events = KV3(bank.block("DATA"))
    prefix = f"sounds/music/{template}/"
    new_prefix = f"sounds/music/{name}/"
    suffix = f".{template}"
    renamed = {}
    root = events.nodes()
    for event_name, event_index, event in root.v:
        if not event_name.endswith(suffix):
            raise ValueError(f"Unexpected event in template: {event_name}")
        renamed[event_name] = event_name.removesuffix(suffix) + f".{name}"
        files = event.get("vsnd_files")
        if files is None:
            raise ValueError(f"{event_name} has no vsnd_files")
        sounds = files.v if isinstance(files.v, list) else [files]
        lengths = []
        for sound in sounds:
            path = sound.v
            if not path.startswith(prefix) or path not in durations:
                raise ValueError(f"{event_name} references a sound outside the kit: {path}")
            lengths.append(durations[path])
        duration = event.get("vsnd_duration")
        if duration is not None:
            duration.set(max(lengths))
    # Keep typed arrays and event properties, then update names and paths in the string table.
    events = KV3(events.encode(root))
    paths = {path: new_prefix + path.removeprefix(prefix) for path in durations}
    events.replace_strings({**renamed, **paths})
    bank.set_block("DATA", events.build())
    if bank.block("RED2") is not None:
        metadata = KV3(bank.block("RED2"))
        replacements = {
            path: new_prefix + path.removeprefix(prefix)
            for path in metadata.strings if path.startswith(prefix)
        }
        metadata.replace_strings({
            **replacements, **renamed, event_bank_path(template): event_bank_path(name),
        })
        bank.set_block("RED2", metadata.build())
    return bank.build()


def make_icon(title, icon_path, template_blob):
    size = (256, 256)
    if icon_path:
        with Image.open(icon_path) as source:
            cover = ImageOps.pad(source.convert("RGBA"), size, Image.Resampling.LANCZOS)
    else:
        cover = Image.new("RGBA", size, "#131d2b")
        draw = ImageDraw.Draw(cover)
        draw.polygon(((0, 0), (256, 0), (256, 30), (0, 170)), fill="#1c4153")
        draw.polygon(((96, 42), (187, 88), (96, 134), (96, 109), (138, 88), (96, 67)), fill="#72e1d1")
        draw.rounded_rectangle((14, 152, 242, 240), 8, fill="#192b3e")
        for font_size in range(34, 9, -1):
            font = ImageFont.load_default(size=font_size)
            if draw.textlength(title, font=font) <= 210:
                break
        draw.text((128, 196), title, anchor="mm", fill="#f3f8fa", font=font)
    return encode_icon(np.asarray(cover), template_blob)


def build(args):
    kit = Kit(args.cs2, args.template)
    vpk = Path(args.cs2) / "game/csgo/pak01_dir.vpk"
    directory, data_start, entries = read_tree(vpk)

    def read(path):
        return read_file(str(vpk), entries[path], directory, data_start)

    bank = event_bank_path(args.slug)
    sound_prefix = f"sounds/music/{args.slug}/"
    if bank + "_c" in entries or any(path.startswith(sound_prefix) for path in entries):
        raise ValueError(f"'{args.slug}' is already a kit in the game")
    track = Track(args.mp3)
    starts = load_starts(args)
    unknown_slots = starts.keys() - dict(kit.slots).keys()
    if unknown_slots:
        raise ValueError(f"Unknown slots for {args.template}: {', '.join(sorted(unknown_slots))}")
    if any(not math.isfinite(start) or start < 0 for start in starts.values()):
        raise ValueError("Slot starts must be finite and nonnegative")

    template = event_bank_path(kit.kit)
    files = {MANIFEST_PATH: extend_manifest(read(MANIFEST_PATH), template, bank)}
    durations = {}
    for slot, original in kit.slots:
        start = starts.get(slot, 0.0)
        seconds = kit.slot_seconds(slot, original, track, starts)
        audio, samples = cut(track.mp3, track.frames, start, seconds, track.sample_rate)
        files[f"{sound_prefix}{slot}.vsnd_c"] = build_vsnd(*kit.template, track.sample_rate, audio, samples)
        duration = samples / track.sample_rate
        durations[f"{kit.prefix}{slot}.vsnd"] = duration
        print(f"  {slot:20s} {duration:6.2f} s from {start:6.2f} s")
    files[bank + "_c"] = make_event_bank(read(template + "_c"), kit.kit, args.slug, durations)
    icon = f"econ/music_kits/{args.slug}"
    template_icon = f"panorama/images/{kit.definition['image_inventory']}_png.vtex_c"
    files[f"panorama/images/{icon}_png.vtex_c"] = make_icon(
        args.name, args.icon, read(template_icon) if template_icon in entries else None,
    )

    mod_dir = Path(args.data) / "mods" / f"music_{args.slug}"
    definition = {
        "type": "music_kit", "id": args.id, "name": args.slug, "display_name": args.name,
        "description": args.description, "image_inventory": icon, "soundevent": bank + "_c",
    }
    for path, data in files.items():
        target = mod_dir / "files" / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    (mod_dir / "content.json").write_text(
        json.dumps({"entries": [definition]}, ensure_ascii=False, indent=2) + "\n", encoding="utf-8",
    )
    write_manifest(mod_dir, args.name, args.description, 10, replace=False)
    print(f"{mod_dir}: music ID {args.id}, {len(durations)} tracks")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cs2", required=True, help="CS2 installation folder")
    parser.add_argument("--data", default=default_data(), help="CSForge data folder")
    parser.add_argument("--mp3", required=True, help="audio source")
    parser.add_argument("--name", required=True, help="kit name in the inventory")
    parser.add_argument("--slug", required=True, help="unique internal name, lowercase ASCII")
    parser.add_argument("--id", type=int, required=True, help="free CSForge music ID (20000-29999)")
    parser.add_argument("--template", default="sasha_01", help="event routing and slot duration template")
    parser.add_argument("--description", default="")
    parser.add_argument("--icon", type=Path, help="cover image (by default a title card is generated)")
    parser.add_argument("--slots", help="slot starts JSON (defaults to the audio's .slots.json)")
    parser.add_argument("--at", action="append", default=[], metavar="SLOT=SECONDS")
    parser.add_argument("--add-item", action="store_true", help="add this kit's item to inventory.txt")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-z][a-z0-9_]{0,47}", args.slug):
        parser.error("--slug must start with a lowercase ASCII letter and contain only a-z, 0-9 or _ (48 characters max)")
    if not 20000 <= args.id <= 29999:
        parser.error("--id must be in the CSForge music kit range 20000-29999")
    try:
        build(args)
        if args.add_item:
            if cs2_running():
                parser.exit(1, "The mod was built. Close CS2 GC before adding the item to inventory.\n")
            inventory = Path(args.data) / "inventory.txt"
            if not inventory.exists():
                inventory.write_text('"items"\n{\n}\n', encoding="utf-8")
            add_kit_item(str(inventory), args.id)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
