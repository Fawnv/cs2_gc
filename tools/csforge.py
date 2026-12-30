#!/usr/bin/env python3
"""CSForge CLI: new / build / pack / run / watch / doctor / ids / publish.

Works from a checkout (python tools/csforge.py ...) or with csforge.cmd / csforge
on PATH. Nothing here launches the game unless a command says so; publish only
writes local files (the zip and the index), it never uploads.
"""
from __future__ import annotations

import argparse
import hashlib
import html
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path

API_VERSION = 1
CSFORGE_API_ID = "csforge_api"
ID_PATTERN = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
SEMVER_PATTERN = re.compile(r"^\d+(?:\.\d+){0,3}$")

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_DATA = REPO_ROOT / "release" / "cs2_gc"

MANIFEST_FIELDS = {
    "id", "name", "author", "version", "description", "enabled", "priority", "api",
    "game_build", "depends", "optional_depends", "conflicts", "load_after", "load_before",
}
CONTENT_FIELDS = {
    "type", "id", "resource", "name", "material", "display_name", "description", "rarity",
    "style", "wear_min", "wear_max", "loot", "image_inventory", "model", "icon_base",
    "tokens", "difficulty", "modes", "soundevent",
}
CONTENT_TYPES = {
    "paint_kit", "music_kit", "sticker", "keychain", "case", "sound", "hud",
    "bot_profile", "localization",
}
FIRST_CONTENT_ID = {
    "paint_kit": 50000, "music_kit": 20000, "sticker": 30000, "keychain": 40000,
    "case": 40000,
}
END_CONTENT_ID = {
    "paint_kit": 59999, "music_kit": 29999, "sticker": 39999, "keychain": 49999,
    "case": 49999,
}
EVENT_NAMES = {
    "on_gc_message", "on_item_created", "on_item_changed", "on_purchase",
    "on_case_opened", "on_craft", "on_match_end", "on_inventory_load",
    "on_inventory_save", "on_store_price", "on_bridge",
}
EVENT_ACTIONS = {"cancel", "set_number", "add_number", "set_string", "replace_string"}
PANORAMA_MODES = {"before", "after", "replace", "override_method"}
PACK_EXCLUDE = {".git", "__pycache__", ".vscode", ".idea", "dist", "build"}
WORKING_DIRS = {"sources", "previews"}
ZIP_LIMIT = (4 << 30) - (1 << 20)
LUA_FORBIDDEN = re.compile(
    r"\b(io|os|debug|package|require|dofile|loadfile|load|collectgarbage)\b")


# ---------------------------------------------------------------- diagnostics

class Diagnostics:
    def __init__(self) -> None:
        self.items: list[tuple[str, str, str]] = []  # level, scope, text

    def error(self, scope: str, text: str) -> None:
        self.items.append(("error", scope, text))

    def warning(self, scope: str, text: str) -> None:
        self.items.append(("warning", scope, text))

    def note(self, scope: str, text: str) -> None:
        self.items.append(("note", scope, text))

    def extend(self, other: "Diagnostics") -> None:
        self.items.extend(other.items)

    def errors(self) -> int:
        return sum(1 for level, _, _ in self.items if level == "error")

    def warnings(self) -> int:
        return sum(1 for level, _, _ in self.items if level == "warning")

    def print(self, verbose: bool = False) -> None:
        for level, scope, text in self.items:
            if level == "note" and not verbose:
                continue
            prefix = {"error": "error  ", "warning": "warning", "note": "note   "}[level]
            where = f"[{scope}] " if scope else ""
            print(f"  {prefix} {where}{text}")


def say(text: str = "") -> None:
    print(text)


def fail(text: str) -> "NoReturn":
    print(f"csforge: {text}", file=sys.stderr)
    raise SystemExit(1)


# ---------------------------------------------------------------- keyvalues

def kv_tokens(text: str):
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "{}":
            yield c
            i += 1
            continue
        if c == '"':
            i += 1
            buf = []
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    nxt = text[i + 1]
                    buf.append({"n": "\n", "t": "\t", "r": "\r"}.get(nxt, nxt))
                    i += 2
                else:
                    buf.append(text[i])
                    i += 1
            if i < n:
                i += 1
            yield "".join(buf)
            continue
        j = i
        while j < n and not text[j].isspace() and text[j] not in '{}"':
            j += 1
        yield text[i:j]
        i = j


def parse_kv(text: str) -> dict:
    """Parse a Source/Valve KeyValues block into nested dicts. Raises ValueError."""
    toks = list(kv_tokens(text))
    pos = 0

    def parse_block(stop_at_brace: bool) -> dict:
        nonlocal pos
        result: dict = {}
        while pos < len(toks):
            key = toks[pos]
            pos += 1
            if key == "}":
                if stop_at_brace:
                    return result
                raise ValueError("unexpected '}'")
            if pos >= len(toks):
                raise ValueError(f"missing value for \"{key}\"")
            nxt = toks[pos]
            pos += 1
            if nxt == "{":
                result[key] = parse_block(True)
            elif nxt == "}":
                raise ValueError(f"missing value for \"{key}\"")
            else:
                result[key] = nxt
        if stop_at_brace:
            raise ValueError("missing '}'")
        return result

    return parse_block(False)


# ---------------------------------------------------------------- versions

def parse_version(text: str):
    if not isinstance(text, str) or not SEMVER_PATTERN.match(text.strip()):
        return None
    parts = [int(x) for x in text.strip().split(".")]
    return tuple(parts + [0] * (4 - len(parts)))


def cmp_version(a, b) -> int:
    return (a > b) - (a < b)


def validate_range(text: str) -> None:
    """Raise ValueError if the version range text is not valid."""
    if not text or not text.strip():
        return
    for clause in text.split("||"):
        _parse_clause(clause)


def _split_comparators(clause: str) -> list[str]:
    words = clause.replace(",", " ").split()
    items: list[str] = []
    i = 0
    while i < len(words):
        word = words[i]
        if word in (">=", "<=", ">", "<", "=", "==", "^", "~"):
            if i + 1 >= len(words):
                raise ValueError(f"operator {word} has no version")
            items.append(word + words[i + 1])
            i += 2
        else:
            items.append(word)
            i += 1
    return items


def _parse_clause(clause: str):
    items = _split_comparators(clause)
    if not items:
        return []
    tests = []
    for item in items:
        m = re.match(r"^(>=|<=|>|<|==|=|\^|~)?(.+)$", item)
        if not m:
            raise ValueError(f"bad version range entry \"{item}\"")
        op, raw = m.group(1) or "", m.group(2)
        if raw == "*":
            if op:
                raise ValueError(f"* can't be used with {op}")
            tests.append(lambda v: True)
            continue
        prefix = None
        if raw.endswith(".*"):
            raw = raw[:-2]
            prefix = raw.split(".")
        elif "." not in raw:
            raise ValueError(f"bad version \"{raw}\"")
        ver = parse_version(raw)
        if ver is None:
            raise ValueError(f"bad version \"{raw}\"")

        def prefix_match(v, parts=prefix or raw.split(".")):
            return tuple(v[:len(parts)]) == tuple(int(x) for x in parts)

        if op in ("", "=", "=="):
            if prefix is not None or (op == "" and len(raw.split(".")) < 3):
                tests.append(prefix_match)
            else:
                tests.append(lambda v, target=ver: cmp_version(v, target) == 0)
        elif op == ">":
            tests.append(lambda v, target=ver: cmp_version(v, target) > 0)
        elif op == ">=":
            tests.append(lambda v, target=ver: cmp_version(v, target) >= 0)
        elif op == "<":
            tests.append(lambda v, target=ver: cmp_version(v, target) < 0)
        elif op == "<=":
            tests.append(lambda v, target=ver: cmp_version(v, target) <= 0)
        elif op == "^":
            major, minor, patch = ver[0], ver[1], ver[2]
            if major > 0:
                upper = (major + 1, 0, 0, 0)
            elif minor > 0:
                upper = (0, minor + 1, 0, 0)
            else:
                upper = (0, 0, patch + 1, 0)
            tests.append(lambda v, low=ver, high=upper: cmp_version(v, low) >= 0 and cmp_version(v, high) < 0)
        elif op == "~":
            upper = (ver[0], ver[1] + 1, 0, 0)
            tests.append(lambda v, low=ver, high=upper: cmp_version(v, low) >= 0 and cmp_version(v, high) < 0)
    return tests


def matches_range(version_text: str, range_text: str) -> bool:
    ver = parse_version(version_text)
    if ver is None:
        return False
    if not range_text or not range_text.strip():
        return True
    for clause in range_text.split("||"):
        tests = _parse_clause(clause)
        if all(test(ver) for test in tests):
            return True
    return False


def split_dependency(entry: str) -> tuple[str, str]:
    entry = entry.strip()
    if not entry:
        raise ValueError("empty dependency")
    m = re.match(r"^([^\s<>=^~]+)\s*(.*)$", entry)
    if not m:
        raise ValueError(f"bad dependency \"{entry}\"")
    name, rng = m.group(1), m.group(2).strip()
    if rng:
        validate_range(rng)
    return name, rng


# ---------------------------------------------------------------- manifest

def valid_mod_id(mod_id: str) -> bool:
    return bool(mod_id) and mod_id not in (".", "..") and bool(ID_PATTERN.match(mod_id))


def safe_rel_file(mod_dir: Path, name: str) -> Path | None:
    if not name or ".." in name or ":" in name or name.startswith(("/", "\\")):
        return None
    path = mod_dir / name.replace("\\", os.sep).replace("/", os.sep)
    try:
        path.resolve().relative_to(mod_dir.resolve())
    except ValueError:
        return None
    return path


def _expect_type(diag: Diagnostics, scope: str, key: str, value, kind, what: str) -> bool:
    ok = isinstance(value, kind) and not (kind is int and isinstance(value, bool))
    if not ok:
        diag.error(scope, f"mod.json: \"{key}\" {what}")
    return ok


def _parse_dep_list(diag: Diagnostics, scope: str, key: str, value) -> list[tuple[str, str]]:
    result: list[tuple[str, str]] = []
    if not isinstance(value, list):
        diag.error(scope, f"mod.json: \"{key}\" has to be a list of strings")
        return result
    for item in value:
        if not isinstance(item, str) or not item.strip():
            diag.error(scope, f"mod.json: \"{key}\" has to be a list of dependency strings")
            continue
        try:
            result.append(split_dependency(item))
        except ValueError as exc:
            diag.error(scope, f"mod.json: \"{key}\": {exc}")
    return result


def _parse_id_list(diag: Diagnostics, scope: str, key: str, value) -> list[str]:
    if not isinstance(value, list):
        diag.error(scope, f"mod.json: \"{key}\" has to be a list of mod ids")
        return []
    result = []
    for item in value:
        if not isinstance(item, str) or not item.strip():
            diag.error(scope, f"mod.json: \"{key}\" has to be a list of mod ids (strings)")
            continue
        result.append(item.strip())
    return result


def _read_legacy_manifest(mod_dir: Path, diag: Diagnostics, scope: str) -> dict:
    path = mod_dir / "mod.txt"
    try:
        root = parse_kv(path.read_text(encoding="utf-8-sig", errors="replace"))
    except (OSError, ValueError) as exc:
        diag.error(scope, f"mod.txt doesn't parse: {exc}")
        return {"id": mod_dir.name, "folder": mod_dir.name}
    block = root.get("mod")
    if not isinstance(block, dict):
        diag.error(scope, "mod.txt doesn't parse (expected \"mod\" { ... })")
        return {"id": mod_dir.name, "folder": mod_dir.name}
    data = {
        "id": mod_dir.name,
        "name": block.get("name", mod_dir.name),
        "author": block.get("author", ""),
        "version": block.get("version", ""),
        "description": block.get("description", ""),
        "enabled": str(block.get("enabled", "1")) != "0",
        "priority": int(block.get("priority", "0")) if str(block.get("priority", "0")).lstrip("-").isdigit() else 0,
    }
    return data


def load_manifest(mod_dir: Path, diag: Diagnostics, scope: str | None = None) -> dict | None:
    scope = scope or mod_dir.name
    json_path = mod_dir / "mod.json"
    txt_path = mod_dir / "mod.txt"
    if json_path.exists():
        try:
            data = json.loads(json_path.read_text(encoding="utf-8-sig"))
        except (OSError, json.JSONDecodeError) as exc:
            diag.error(scope, f"mod.json doesn't parse: {exc}")
            return None
        if not isinstance(data, dict):
            diag.error(scope, "mod.json has to be a JSON object")
            return None
    elif txt_path.exists():
        data = _read_legacy_manifest(mod_dir, diag, scope)
    else:
        diag.error(scope, "no mod.json or mod.txt")
        return None

    info: dict = {
        "folder": mod_dir.name, "dir": str(mod_dir), "id": mod_dir.name,
        "name": data.get("name", mod_dir.name) if isinstance(data.get("name"), str) else mod_dir.name,
        "author": "", "version": "", "description": "", "enabled": True, "priority": 0,
        "api": API_VERSION, "depends": [], "optional_depends": [], "conflicts": [],
        "load_after": [], "load_before": [], "game_build": "", "has_manifest_id": False,
    }
    if txt_path.exists() and not json_path.exists():
        info.update({
            "id": mod_dir.name, "author": str(data.get("author", "")),
            "version": str(data.get("version", "")), "description": str(data.get("description", "")),
            "enabled": bool(data.get("enabled", True)), "priority": int(data.get("priority", 0)),
        })
        if info["version"] and parse_version(info["version"]) is None:
            diag.warning(scope, f"mod.txt: \"version\": \"{info['version']}\" is not a semver (mods can't require it by range)")
        return info

    for key in data:
        if key not in MANIFEST_FIELDS:
            diag.warning(scope, f"mod.json: unknown field \"{key}\" (ignored)")
    if "id" in data:
        if _expect_type(diag, scope, "id", data["id"], str, "has to be a string"):
            if not valid_mod_id(data["id"]):
                diag.error(scope, "mod.json: \"id\" has to be 1 to 64 letters, digits, '_', '-' or '.' (no spaces)")
            else:
                info["id"] = data["id"]
                info["has_manifest_id"] = True
    for key in ("name", "author", "version", "description"):
        if key in data:
            if _expect_type(diag, scope, key, data[key], str, "has to be a string"):
                info[key] = data[key]
    if "enabled" in data:
        if _expect_type(diag, scope, "enabled", data["enabled"], bool, "has to be true or false"):
            info["enabled"] = data["enabled"]
    if "priority" in data:
        if _expect_type(diag, scope, "priority", data["priority"], int, "has to be a whole number"):
            info["priority"] = data["priority"]
    if "api" in data:
        if _expect_type(diag, scope, "api", data["api"], int, "has to be a whole number"):
            if data["api"] < 1:
                diag.error(scope, "mod.json: \"api\" has to be 1 or more")
            else:
                info["api"] = data["api"]
    if "game_build" in data:
        if _expect_type(diag, scope, "game_build", data["game_build"], str, "has to be a version range string"):
            try:
                validate_range(data["game_build"])
                info["game_build"] = data["game_build"]
            except ValueError as exc:
                diag.error(scope, f"mod.json: \"game_build\": {exc}")
    for key in ("depends", "optional_depends", "conflicts"):
        if key in data:
            info[key] = _parse_dep_list(diag, scope, key, data[key])
    for key in ("load_after", "load_before"):
        if key in data:
            info[key] = _parse_id_list(diag, scope, key, data[key])
    if info["version"] and parse_version(info["version"]) is None:
        diag.warning(scope, f"mod.json: \"version\": \"{info['version']}\" is not valid, mods can't require it by version range")
    return info


def parse_panorama(mod_dir: Path, diag: Diagnostics, scope: str) -> list[dict]:
    """Returns the patch entries with their conflict keys filled in."""
    path = mod_dir / "panorama.txt"
    if not path.exists():
        return []
    try:
        root = parse_kv(path.read_text(encoding="utf-8-sig", errors="replace"))
    except (OSError, ValueError) as exc:
        diag.error(scope, f"panorama.txt doesn't parse: {exc}")
        return []
    panorama = root.get("panorama")
    if not isinstance(panorama, dict):
        diag.error(scope, "panorama.txt doesn't parse (expected \"panorama\" { \"1\" { ... } })")
        return []
    patches: list[dict] = []
    for name, entry in panorama.items():
        if not isinstance(entry, dict):
            continue
        what = f"panorama.txt patch {name}"
        file_name = str(entry.get("file", "")).replace("\\", "/").lower()
        mode = str(entry.get("mode", "before")).lower()
        selector = str(entry.get("selector", ""))
        anchor = str(entry.get("anchor", ""))
        code = str(entry.get("code", ""))
        patchpoint = str(entry.get("patchpoint", ""))
        if not file_name or not file_name.endswith("_c"):
            diag.error(scope, f"{what}: \"file\" has to be a compiled game file (panorama/scripts/...vts_c)")
        if mode not in PANORAMA_MODES:
            diag.error(scope, f"{what}: unknown mode \"{mode}\" (before, after, replace, override_method)")
        selector_text = selector
        if selector:
            selector_path = safe_rel_file(mod_dir, selector)
            if selector_path is not None and selector_path.is_file():
                try:
                    selector_text = selector_path.read_text(encoding="utf-8-sig", errors="replace")
                except OSError as exc:
                    diag.error(scope, f"{what}: selector file can't be read: {exc}")
        else:
            anchor_path = safe_rel_file(mod_dir, anchor)
            if anchor_path is None or not anchor_path.is_file():
                diag.error(scope, f"{what}: anchor \"{anchor}\" isn't in the mod folder")
            else:
                try:
                    selector_text = anchor_path.read_text(encoding="utf-8-sig", errors="replace")
                except OSError as exc:
                    diag.error(scope, f"{what}: anchor file can't be read: {exc}")
        code_path = safe_rel_file(mod_dir, code)
        if code_path is None or not code_path.is_file():
            diag.error(scope, f"{what}: code \"{code}\" isn't in the mod folder")
        game_build = str(entry.get("game_build", ""))
        if game_build:
            try:
                validate_range(game_build)
            except ValueError as exc:
                diag.error(scope, f"{what}: game_build range is invalid: {exc}")
        implies_key = ""
        if selector_text:
            implies_key = f"{file_name}|selector:{selector_text}"
        if patchpoint:
            implies_key = f"{file_name}|patchpoint:{patchpoint}"
        patches.append({
            "what": what, "file": file_name, "mode": mode,
            "selector_key": f"{file_name}|selector:{selector_text}" if selector_text else "",
            "patchpoint_key": f"{file_name}|patchpoint:{patchpoint}" if patchpoint else "",
            "key": implies_key,
        })
    return patches


def parse_events(mod_dir: Path, diag: Diagnostics, scope: str) -> None:
    path = mod_dir / "events.json"
    if not path.exists():
        return
    try:
        root = json.loads(path.read_text(encoding="utf-8-sig"))
    except (OSError, json.JSONDecodeError) as exc:
        diag.error(scope, f"events.json doesn't parse: {exc}")
        return
    if not isinstance(root, dict) or not isinstance(root.get("handlers"), list):
        diag.error(scope, "events.json needs a \"handlers\" array")
        return
    for idx, handler in enumerate(root["handlers"]):
        what = f"events.json handlers[{idx}]"
        if not isinstance(handler, dict):
            diag.error(scope, f"{what} has to be an object")
            continue
        event = handler.get("event")
        if not isinstance(event, str) or event not in EVENT_NAMES:
            diag.error(scope, f"{what}: unknown event \"{event}\"")
        if "priority" in handler and not (isinstance(handler["priority"], int) and not isinstance(handler["priority"], bool)):
            diag.error(scope, f"{what}: \"priority\" has to be a whole number")
        actions = handler.get("actions")
        if not isinstance(actions, list) or not actions:
            diag.error(scope, f"{what}: needs a non-empty \"actions\" array")
            continue
        for aidx, action in enumerate(actions):
            a_what = f"{what} actions[{aidx}]"
            if not isinstance(action, dict):
                diag.error(scope, f"{a_what} has to be an object")
                continue
            action_type = action.get("type")
            if action_type not in EVENT_ACTIONS:
                diag.error(scope, f"{a_what}: unknown action \"{action_type}\"")
                continue
            if action_type in ("set_number", "add_number"):
                if not isinstance(action.get("field"), str) or not isinstance(action.get("value"), (int, float)):
                    diag.error(scope, f"{a_what}: needs string \"field\" and number \"value\"")
            elif action_type in ("set_string", "replace_string"):
                if not isinstance(action.get("field"), str):
                    diag.error(scope, f"{a_what}: needs string \"field\"")
                if action_type == "set_string" and not isinstance(action.get("value"), str):
                    diag.error(scope, f"{a_what}: needs string \"value\"")
                if action_type == "replace_string" and not (isinstance(action.get("from"), str) and isinstance(action.get("to"), str)):
                    diag.error(scope, f"{a_what}: needs string \"from\" and \"to\"")


def parse_content(mod_dir: Path, diag: Diagnostics, scope: str) -> list[dict]:
    path = mod_dir / "content.json"
    if not path.exists():
        return []
    try:
        root = json.loads(path.read_text(encoding="utf-8-sig"))
    except (OSError, json.JSONDecodeError) as exc:
        diag.error(scope, f"content.json doesn't parse: {exc}")
        return []
    if not isinstance(root, dict):
        diag.error(scope, "content.json has to be a JSON object")
        return []
    for key in root:
        if key != "entries":
            diag.error(scope, f"content.json: unknown field \"{key}\"")
    entries = root.get("entries")
    if not isinstance(entries, list):
        diag.error(scope, "content.json needs an \"entries\" array")
        return []
    result: list[dict] = []
    for idx, entry in enumerate(entries):
        what = f"content.json entries[{idx}]"
        if not isinstance(entry, dict):
            diag.error(scope, f"{what} has to be an object")
            continue
        entry_type = entry.get("type")
        if not isinstance(entry_type, str) or entry_type not in CONTENT_TYPES:
            diag.error(scope, f"{what}.type is unknown")
            continue
        for key in entry:
            if key not in CONTENT_FIELDS:
                diag.warning(scope, f"{what} has unknown field \"{key}\"")
        entry_id = entry.get("id")
        auto = entry_id == "auto"
        if auto:
            pass
        elif not isinstance(entry_id, int) or isinstance(entry_id, bool) or entry_id <= 0:
            diag.error(scope, f"{what}.id has to be a positive integer or \"auto\"")
            continue
        def req_str(field: str) -> bool:
            if not isinstance(entry.get(field), str) or not entry[field]:
                diag.error(scope, f"{what}: {entry_type} needs string \"{field}\"")
                return False
            return True
        if entry_type == "paint_kit":
            for field in ("name", "material", "rarity"):
                req_str(field)
            for field in ("style", "wear_min", "wear_max"):
                if field not in entry:
                    diag.error(scope, f"{what}: paint_kit needs field \"{field}\"")
        elif entry_type == "sticker":
            req_str("name")
            req_str("rarity")
            if req_str("material"):
                material = entry["material"]
                rel = safe_rel_file(mod_dir, "files/" + str(material) + "_c")
                if rel is None or not rel.is_file():
                    diag.error(scope, f"{what}: sticker material resource files/{material}_c is missing")
        elif entry_type == "case":
            req_str("name")
        elif entry_type == "keychain":
            req_str("name")
        result.append({"type": entry_type, "id": entry_id})
    return result


def strip_lua_comments(text: str) -> str:
    text = re.sub(r"--\[(=*)\[.*?\]\1\]", " ", text, flags=re.DOTALL)
    return re.sub(r"--[^\n]*", " ", text)


def check_lua_scripts(mod_dir: Path, diag: Diagnostics, scope: str) -> int:
    scripts = mod_dir / "scripts"
    if not scripts.is_dir():
        return 0
    count = 0
    for path in sorted(scripts.glob("*.lua")):
        count += 1
        try:
            text = path.read_text(encoding="utf-8-sig", errors="replace")
        except OSError as exc:
            diag.error(scope, f"scripts/{path.name} can't be read: {exc}")
            continue
        hits = sorted({m.group(1) for m in LUA_FORBIDDEN.finditer(strip_lua_comments(text))})
        if hits:
            diag.warning(scope, f"scripts/{path.name} names sandboxed globals: {', '.join(hits)} (nil in CSForge Lua)")
    return count


def load_project(mod_dir: Path, diag: Diagnostics, scope: str | None = None, check_files: bool = True) -> dict | None:
    mod_dir = mod_dir.resolve()
    info = load_manifest(mod_dir, diag, scope)
    if info is None:
        return None
    scope = scope or mod_dir.name
    info["panorama"] = parse_panorama(mod_dir, diag, scope) if (check_files or (mod_dir / "panorama.txt").exists()) else []
    if check_files:
        parse_events(mod_dir, diag, scope)
        info["content"] = parse_content(mod_dir, diag, scope)
        info["lua_scripts"] = check_lua_scripts(mod_dir, diag, scope)
        for name in ("items_game.txt", "items_game_override.txt", "items_extra.txt", "localization.txt", "panorama.txt"):
            if (mod_dir / name).exists() and (mod_dir / name).is_file():
                if name in ("items_game.txt", "items_game_override.txt", "items_extra.txt"):
                    try:
                        parse_kv((mod_dir / name).read_text(encoding="utf-8-sig", errors="replace"))
                    except (OSError, ValueError) as exc:
                        diag.error(scope, f"{name} doesn't parse: {exc}")
        files_dir = mod_dir / "files"
        info["file_count"] = sum(1 for p in files_dir.rglob("*") if p.is_file()) if files_dir.is_dir() else 0
    else:
        info["content"] = []
        info["lua_scripts"] = 0
        info["file_count"] = 0
    return info

# ---------------------------------------------------------------- environment

def default_cs2_root() -> Path | None:
    env = os.environ.get("CS2_ROOT")
    if env:
        return Path(env)
    for script in (REPO_ROOT / "run_cs2_gc.cmd", REPO_ROOT / "run_cs2_gc.sh"):
        if not script.is_file():
            continue
        try:
            text = script.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        m = re.search(r"CS2_ROOT\s*=\s*\"?([^\"\r\n]+)", text)
        if m:
            return Path(m.group(1).strip())
    for candidate in (
        Path(r"C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive"),
        Path.home() / ".steam/steam/steamapps/common/Counter-Strike Global Offensive",
        Path.home() / ".local/share/Steam/steamapps/common/Counter-Strike Global Offensive",
    ):
        if candidate.exists():
            return candidate
    return None


def read_game_version(cs2_root: Path | None) -> str:
    if cs2_root is None:
        return ""
    steam_inf = cs2_root / "game" / "csgo" / "steam.inf"
    try:
        text = steam_inf.read_text(encoding="utf-8-sig", errors="replace")
    except OSError:
        return ""
    m = re.search(r"^PatchVersion=(.+)$", text, re.MULTILINE)
    return m.group(1).strip() if m else ""


def config_mods_state(data_dir: Path, key: str = "mods") -> str:
    path = data_dir / "config.txt"
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return "missing"
    m = re.search(rf'"{re.escape(key)}"\s+"(\d+)"', text)
    return m.group(1) if m else "missing"


def ensure_mods_enabled(data_dir: Path) -> None:
    path = data_dir / "config.txt"
    data = path.read_bytes() if path.exists() else b""
    pattern = re.compile(rb'"mods"[ \t]+"\d+"')
    if pattern.search(data):
        new_data = pattern.sub(b'"mods"\t"1"', data, count=1)
    else:
        new_data = data
        if new_data and not new_data.endswith(b"\n"):
            new_data += b"\n"
        new_data += b'\n// CSForge (mod loader): cs2_gc\\mods\\<mod>\n"mods"\t"1"\n'
    if new_data != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(new_data)


def scan_installed(data_dir: Path, diag: Diagnostics, check_files: bool = False) -> list[dict]:
    mods_dir = data_dir / "mods"
    if not mods_dir.is_dir():
        return []
    result: list[dict] = []
    for child in sorted(mods_dir.iterdir(), key=lambda p: p.name.lower()):
        if not child.is_dir() or child.name.startswith(("_", ".")):
            continue
        if not (child / "mod.json").exists() and not (child / "mod.txt").exists():
            continue
        info = load_project(child, diag, child.name, check_files=check_files)
        if info is None:
            continue
        if not check_files:
            info["content"] = parse_content(child, diag, child.name)
        result.append(info)
    return result


def check_set(mods: list[dict], diag: Diagnostics, game_version: str = "",
              allow_missing_deps: bool = False, data_dir: Path | None = None) -> None:
    """Dependency, conflict, load order and panorama patch checks over a set of mods."""
    enabled = [m for m in mods if m.get("enabled", True)]
    by_id: dict[str, dict] = {}
    for m in enabled:
        key = m["id"].lower()
        if key in by_id:
            diag.error(m["folder"], f"id \"{m['id']}\" is also used by mods\\{by_id[key]['folder']}")
        else:
            by_id[key] = m

    for m in enabled:
        scope = m["folder"]
        if m.get("api", API_VERSION) > API_VERSION:
            diag.error(scope, f"made for CSForge API {m['api']}, this csforge has API {API_VERSION}")
        if m.get("game_build") and game_version:
            if not matches_range(game_version, m["game_build"]):
                diag.error(scope, f"game_build \"{m['game_build']}\" doesn't match the game ({game_version})")
        for name, rng in m.get("depends", []):
            if name.lower() == CSFORGE_API_ID:
                if rng not in ("", "*"):
                    diag.error(scope, 'csforge_api has no version metadata; use "csforge_api" or "csforge_api *" in depends')
                elif data_dir is not None:
                    if os.name != "nt":
                        diag.error(scope, "requires csforge_api.dll; native DLLs are supported only on Windows")
                    elif not (data_dir / "native_mods" / "csforge_api.dll").is_file():
                        diag.error(scope, f"requires csforge_api.dll; install it in {data_dir / 'native_mods'}")
                    elif config_mods_state(data_dir, "native_mods") in ("0", "missing"):
                        diag.error(scope, 'requires csforge_api.dll; enable "native_mods" "1" in config.txt')
                continue
            dep = by_id.get(name.lower())
            if dep is None:
                if not allow_missing_deps:
                    diag.error(scope, f"depends on \"{name}\", which isn't installed")
            elif dep is m:
                diag.error(scope, f"depends on itself (\"{name}\")")
            elif rng:
                if not dep["version"] or parse_version(dep["version"]) is None:
                    diag.error(scope, f"depends on \"{name}\" {rng}, it has no valid version")
                elif not matches_range(dep["version"], rng):
                    diag.error(scope, f"depends on \"{name}\" {rng}, it has {dep['version']}")
        for name, rng in m.get("optional_depends", []):
            dep = by_id.get(name.lower())
            if dep is None or dep is m:
                continue
            if rng and dep["version"] and parse_version(dep["version"]) is not None and not matches_range(dep["version"], rng):
                diag.warning(scope, f"optional dependency \"{name}\" is {dep['version']}, the mod asks for {rng}")
        for name, rng in m.get("conflicts", []):
            other = by_id.get(name.lower())
            if other is None or other is m:
                continue
            if rng and not matches_range(other["version"], rng):
                continue
            other_version = other["version"] or "no version"
            diag.error(scope, f"conflicts with \"{other['id']}\" ({other_version})")
        for name in m.get("load_after", []):
            if name.lower() not in by_id and not allow_missing_deps:
                diag.warning(scope, f"load_after: no mod with id \"{name}\"")
        for name in m.get("load_before", []):
            if name.lower() not in by_id and not allow_missing_deps:
                diag.warning(scope, f"load_before: no mod with id \"{name}\"")

    # load order edges
    edges: set[tuple[str, str]] = set()
    for m in enabled:
        folder = m["folder"]
        for name, _ in m.get("depends", []):
            if name.lower() == CSFORGE_API_ID:
                continue
            dep = by_id.get(name.lower())
            if dep is not None and dep is not m:
                edges.add((dep["folder"], folder))
        for name, _ in m.get("optional_depends", []):
            dep = by_id.get(name.lower())
            if dep is not None and dep is not m:
                edges.add((dep["folder"], folder))
        for name in m.get("load_after", []):
            dep = by_id.get(name.lower())
            if dep is not None and dep is not m:
                edges.add((dep["folder"], folder))
        for name in m.get("load_before", []):
            dep = by_id.get(name.lower())
            if dep is not None and dep is not m:
                edges.add((folder, dep["folder"]))
    indegree = {m["folder"]: 0 for m in enabled}
    out: dict[str, list[str]] = {m["folder"]: [] for m in enabled}
    for a, b in sorted(edges):
        out[a].append(b)
        indegree[b] += 1
    ready = sorted(f for f, d in indegree.items() if d == 0)
    placed: list[str] = []
    while ready:
        current = ready.pop(0)
        placed.append(current)
        for nxt in out[current]:
            indegree[nxt] -= 1
            if indegree[nxt] == 0:
                ready.append(nxt)
                ready.sort()
    if len(placed) != len(enabled):
        leftover = {f for f in indegree if f not in placed}
        state: dict[str, int] = {}
        stack: list[str] = []

        def find_cycle(node: str) -> bool:
            state[node] = 1
            stack.append(node)
            for nxt in out[node]:
                if nxt not in leftover:
                    continue
                if state.get(nxt, 0) == 0:
                    if find_cycle(nxt):
                        return True
                elif state.get(nxt, 0) == 1:
                    at = stack.index(nxt)
                    cycle = stack[at:] + [nxt]
                    diag.error("load order", "load order cycle: " + " -> ".join(cycle))
                    return True
            stack.pop()
            state[node] = 2
            return False

        for node in sorted(leftover):
            if state.get(node, 0) == 0 and find_cycle(node):
                break
        if diag.errors() == 0:
            diag.error("load order", "can't be ordered: load order cycle")

    # panorama conflicts: the game applies patches in load order, the first wins
    registry: dict[str, str] = {}
    ordered = sorted(
        enabled,
        key=lambda m: (m.get("priority", 0), m["folder"].lower()))
    for m in ordered:
        for patch in m.get("panorama", []):
            keys = [k for k in (patch.get("selector_key"), patch.get("patchpoint_key")) if k]
            prior = next((registry[k] for k in keys if k in registry), None)
            if prior is not None:
                detail = patch.get("patchpoint_key") or patch.get("selector_key") or patch.get("file", "")
                diag.error(m["folder"], f"{patch.get('what', 'panorama patch')}: panorama patch conflict: {detail} is already patched by {prior}")
                continue
            for key in keys:
                registry[key] = m["folder"]


def content_allocations(mods: list[dict], diag: Diagnostics, scope_errors: bool = True) -> tuple[list[dict], list[dict]]:
    """Explicit ids are checked for duplicates, auto ids are allocated like the loader does."""
    enabled = [m for m in mods if m.get("enabled", True)]
    used: dict[tuple[str, int], str] = {}
    rows: list[dict] = []
    duplicates: list[dict] = []
    for m in enabled:
        for entry in m.get("content", []):
            entry_type = entry.get("type")
            entry_id = entry.get("id")
            if isinstance(entry_id, int):
                key = (entry_type, entry_id)
                if key in used:
                    duplicate = {"type": entry_type, "id": entry_id, "mod": m["folder"], "other": used[key]}
                    duplicates.append(duplicate)
                    if scope_errors:
                        diag.error(m["folder"], f"content.json: {entry_type} / {entry_id} is already used by mods\\{used[key]}")
                else:
                    used[key] = m["folder"]
                rows.append({"mod": m["folder"], "type": entry_type, "declared": entry_id, "resolved": entry_id})
    for m in enabled:
        for entry in m.get("content", []):
            if entry.get("id") != "auto":
                continue
            entry_type = entry.get("type")
            number = FIRST_CONTENT_ID.get(entry_type, 60000)
            end = END_CONTENT_ID.get(entry_type, 69999)
            while (entry_type, number) in used and number <= end:
                number += 1
            if number > end:
                if scope_errors:
                    diag.error(m["folder"], f"content.json: no free auto ID for {entry_type}")
                rows.append({"mod": m["folder"], "type": entry_type, "declared": "auto", "resolved": None})
                continue
            used[(entry_type, number)] = m["folder"]
            rows.append({"mod": m["folder"], "type": entry_type, "declared": "auto", "resolved": number})
    return rows, duplicates


# ---------------------------------------------------------------- ids

def cmd_ids(args) -> int:
    data_dir = Path(args.data).resolve() if args.data else DEFAULT_DATA
    projects = [Path(p).resolve() for p in args.project] if args.project else []
    if not projects and (Path.cwd() / "mod.json").exists():
        projects.append(Path.cwd())
    diag = Diagnostics()
    mods: list[dict] = []
    project_folders = {p.name for p in projects}
    for p in projects:
        info = load_project(p, diag, p.name, check_files=True)
        if info:
            mods.append(info)
    for m in scan_installed(data_dir, diag, check_files=False):
        if m["folder"] in project_folders:
            continue
        mods.append(m)
    rows, duplicates = content_allocations(mods, diag, scope_errors=False)
    if args.json:
        print(json.dumps({"mods": rows, "duplicates": duplicates}, indent=2, ensure_ascii=False))
        return 1 if duplicates else 0
    if not rows:
        say("no content.json entries found")
    else:
        say(f"{'mod':20} {'type':12} {'declared':>10} {'id':>8}")
        for row in rows:
            resolved = "-" if row["resolved"] is None else str(row["resolved"])
            say(f"{row['mod'][:20]:20} {row['type']:12} {str(row['declared']):>10} {resolved:>8}")
    for dup in duplicates:
        print(f"error   [{dup['mod']}] {dup['type']} / {dup['id']} is already used by mods\\{dup['other']}", file=sys.stderr)
    if diag.errors():
        diag.print()
        return 1
    return 1 if duplicates else 0


# ---------------------------------------------------------------- pack / build

def collect_mod_files(mod_dir: Path, with_sources: bool = False) -> list[tuple[str, Path]]:
    folder = mod_dir.name
    entries: list[tuple[str, Path]] = []
    for root, dirs, files in os.walk(mod_dir):
        root_path = Path(root)
        rel_root = root_path.relative_to(mod_dir)
        top = rel_root.parts[0] if rel_root.parts else ""
        if rel_root == Path("."):
            dirs[:] = sorted(
                d for d in dirs
                if d not in PACK_EXCLUDE and (with_sources or d not in WORKING_DIRS))
        else:
            dirs[:] = sorted(d for d in dirs if d not in {".git", "__pycache__"})
            if not with_sources and top in WORKING_DIRS:
                dirs[:] = []
                continue
        for name in sorted(files):
            path = root_path / name
            inside = path.relative_to(mod_dir).as_posix()
            entries.append((f"{folder}/{inside}", path))
    return entries


def pack_zip(mod_dir: Path, out_dir: Path, with_sources: bool = False, version: str = "") -> Path:
    mod_dir = mod_dir.resolve()
    folder = mod_dir.name
    if not (mod_dir / "mod.json").exists() and not (mod_dir / "mod.txt").exists():
        fail(f"{mod_dir} has no mod.json or mod.txt: not a CSForge mod")
    entries = collect_mod_files(mod_dir, with_sources)
    total = sum(p.stat().st_size for _, p in entries)
    if total > ZIP_LIMIT or len(entries) >= 65535:
        fail(f"{folder}: {total / 1e9:.1f} GB in {len(entries)} files, more than a zip without zip64 holds")
    out_dir.mkdir(parents=True, exist_ok=True)
    stem = f"{folder}-{version}" if version else folder
    zip_path = out_dir / (stem + ".zip")
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6, allowZip64=False) as z:
        for inside, path in entries:
            stored = inside.endswith(("_c", ".png", ".mp3", ".webm"))
            z.write(path, inside, compress_type=zipfile.ZIP_STORED if stored else zipfile.ZIP_DEFLATED)
    return zip_path


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def checked_project(project: Path, diag: Diagnostics) -> dict | None:
    project = project.resolve()
    if not project.is_dir():
        diag.error("", f"project folder not found: {project}")
        return None
    if not (project / "mod.json").exists() and not (project / "mod.txt").exists():
        diag.error("", f"{project} has no mod.json or mod.txt: not a CSForge mod")
        return None
    info = load_project(project, diag, project.name, check_files=True)
    if info is None:
        return None
    check_set([info], diag, game_version="", allow_missing_deps=True)
    return info


def cmd_build(args) -> int:
    project = Path(args.project or ".").resolve()
    diag = Diagnostics()
    say(f"CSForge build: {project.name}")
    info = checked_project(project, diag)
    diag.print(verbose=True)
    if info is None or diag.errors():
        print(f"build failed: {diag.errors()} error(s), {diag.warnings()} warning(s)", file=sys.stderr)
        return 1
    out_dir = Path(args.out).resolve() if args.out else project / "dist"
    if info["version"] and parse_version(info["version"]) is None:
        diag.warning(project.name, f"version \"{info['version']}\" is not semver: archive name uses it as-is")
    zip_path = pack_zip(project, out_dir, args.with_sources, info["version"] if parse_version(info["version"]) else "")
    with zipfile.ZipFile(zip_path) as z:
        entries = z.namelist()
        total = sum(zi.file_size for zi in z.infolist())
    say(f"  id       {info['id']} {info['version'] or '(no version)'}  api {info['api']}")
    say(f"  files    {len(entries)} entries, {total / 1048576:.2f} MB unpacked, {info.get('lua_scripts', 0)} lua script(s)")
    say(f"  archive  {zip_path}")
    say(f"  sha256   {file_sha256(zip_path)}")
    if diag.warnings():
        say(f"  warnings {diag.warnings()}")
    return 0


def cmd_pack(args) -> int:
    project = Path(args.project or ".").resolve()
    diag = Diagnostics()
    info = checked_project(project, diag)
    if info is None or diag.errors():
        diag.print(verbose=True)
        return 1
    out_dir = Path(args.out).resolve() if args.out else project / "dist"
    zip_path = pack_zip(project, out_dir, args.with_sources, info["version"] if parse_version(info["version"]) else "")
    say(f"{zip_path}: {len(collect_mod_files(project, args.with_sources))} files, {zip_path.stat().st_size / 1048576:.2f} MB")
    return 0

# ---------------------------------------------------------------- doctor

def cmd_doctor(args) -> int:
    diag = Diagnostics()
    explicit_project = args.project is not None
    project = Path(args.project or ".").resolve()
    has_project = (project / "mod.json").exists() or (project / "mod.txt").exists()
    if explicit_project and not has_project:
        diag.error("", f"{project} has no mod.json or mod.txt: not a CSForge mod")
    if args.project_only and not has_project:
        diag.error("", "project mode needs a project folder with mod.json or mod.txt")
        has_project = False

    cs2_root = Path(args.cs2).resolve() if args.cs2 else default_cs2_root()
    data_dir = Path(args.data).resolve() if args.data else DEFAULT_DATA
    game_version = "" if args.project_only else read_game_version(cs2_root)
    installed: list[dict] = []
    project_info: dict | None = None

    if has_project:
        project_info = load_project(project, diag, project.name, check_files=True)
    if not args.project_only:
        if cs2_root is None or not cs2_root.is_dir():
            diag.error("environment", "CS2 folder not found; pass --cs2 <dir> or set CS2_ROOT")
        else:
            if not (cs2_root / "game" / "csgo" / "steam.inf").is_file():
                diag.warning("environment", f"game\\csgo\\steam.inf not found under {cs2_root}; game_build can't be checked")
            elif not game_version:
                diag.warning("environment", f"PatchVersion missing in {cs2_root / 'game/csgo/steam.inf'}")
            if not (cs2_root / "game" / "bin" / "win64" / "cs2.exe").is_file() and not (cs2_root / "game" / "bin" / "win64" / "cs2.exe").is_file():
                if not (cs2_root / "game" / "csgo").is_dir():
                    diag.warning("environment", f"game\\csgo not found under {cs2_root}")
        if not data_dir.is_dir():
            diag.warning("environment", f"data folder not found: {data_dir}")
        else:
            exe = data_dir.parent / ("cs2_gc.exe" if os.name == "nt" else "cs2_gc_launcher")
            if not exe.exists():
                diag.warning("environment", f"{exe.name} not found in {data_dir.parent}")
            state = config_mods_state(data_dir)
            if state == "0":
                diag.warning("environment", f"config.txt has \"mods\" \"0\": CSForge won't load mods ({data_dir / 'config.txt'})")
            elif state == "missing":
                diag.warning("environment", f"config.txt has no \"mods\" entry; run csforge run to enable mods")
            installed = scan_installed(data_dir, diag, check_files=False)
        combined = list(installed)
        if project_info is not None:
            combined = [m for m in combined if m["folder"] != project_info["folder"]] + [project_info]
        if combined:
            check_set(combined, diag, game_version, data_dir=data_dir)
            content_allocations(combined, diag, scope_errors=True)
    elif project_info is not None:
        check_set([project_info], diag, allow_missing_deps=True)
        content_allocations([project_info], diag, scope_errors=True)

    ok = diag.errors() == 0 and (not args.strict or diag.warnings() == 0)
    if args.json:
        payload = {
            "ok": ok,
            "errors": diag.errors(),
            "warnings": diag.warnings(),
            "game_version": game_version or None,
            "data": str(data_dir),
            "cs2": str(cs2_root) if cs2_root else None,
            "mods": len(installed),
            "diagnostics": [
                {"level": level, "scope": scope, "text": text}
                for level, scope, text in diag.items if level != "note"
            ],
        }
        print(json.dumps(payload, indent=2, ensure_ascii=False))
    else:
        say(f"doctor: {cs2_root if not args.project_only else 'project only'}  data: {data_dir if not args.project_only else '-'}")
        if game_version:
            say(f"  game     {game_version}")
        if project_info is not None:
            say(f"  project  {project_info['id']} {project_info['version'] or '(no version)'} api {project_info['api']}  "
                f"lua {project_info.get('lua_scripts', 0)}  files {project_info.get('file_count', 0)}")
        if not args.project_only:
            say(f"  mods     {len(installed)} installed")
        diag.print(verbose=args.verbose)
        if not diag.items:
            say("  ok       no problems found")
        say(f"{'OK' if ok else 'FAILED'}: {diag.errors()} error(s), {diag.warnings()} warning(s)")
    return 0 if ok else 1


# ---------------------------------------------------------------- publish

def cmd_publish(args) -> int:
    project = Path(args.project or ".").resolve()
    diag = Diagnostics()
    info = checked_project(project, diag)
    if info is None or diag.errors():
        diag.print(verbose=True)
        return 1
    if not info["version"] or parse_version(info["version"]) is None:
        fail("publish needs a valid semver \"version\" in mod.json")
    out_dir = Path(args.out).resolve() if args.out else project / "dist"
    zip_path = pack_zip(project, out_dir, args.with_sources, info["version"])
    digest = file_sha256(zip_path)
    index_path = Path(args.index).resolve() if args.index else out_dir / "index.json"
    if index_path.exists():
        try:
            index = json.loads(index_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            fail(f"index {index_path} doesn't parse: {exc}")
        if not isinstance(index, dict) or not isinstance(index.get("mods"), dict):
            fail(f"index {index_path} has an unexpected shape")
    else:
        index = {"schema": 1, "mods": {}}
    mod_entry = index["mods"].setdefault(info["id"], {"id": info["id"], "name": info["name"], "versions": {}})
    mod_entry["name"] = info["name"]
    mod_entry["description"] = info.get("description", "")
    mod_entry["author"] = info.get("author", "")
    if not isinstance(mod_entry.get("versions"), dict):
        mod_entry["versions"] = {}
    version_entry = {
        "file": zip_path.name,
        "sha256": digest,
        "size": zip_path.stat().st_size,
        "api": info["api"],
        "published": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "depends": [f"{n} {r}".strip() for n, r in info.get("depends", [])],
        "optional_depends": [f"{n} {r}".strip() for n, r in info.get("optional_depends", [])],
        "conflicts": [f"{n} {r}".strip() for n, r in info.get("conflicts", [])],
    }
    if info.get("game_build"):
        version_entry["game_build"] = info["game_build"]
    if args.base_url:
        version_entry["url"] = args.base_url.rstrip("/") + "/" + zip_path.name
    if args.signature:
        version_entry["signature"] = args.signature
    mod_entry["versions"][info["version"]] = version_entry
    valid_versions = [(parse_version(v), v) for v in mod_entry["versions"] if parse_version(v) is not None]
    if valid_versions:
        mod_entry["latest"] = max(valid_versions)[1]
    index_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = index_path.with_suffix(index_path.suffix + ".tmp")
    tmp_path.write_text(json.dumps(index, indent=2, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n")
    os.replace(tmp_path, index_path)
    say(f"published {info['id']} {info['version']} to local index")
    say(f"  archive  {zip_path}")
    say(f"  sha256   {digest}")
    say(f"  index    {index_path}")
    return 0


# ---------------------------------------------------------------- deploy / run / watch

def sync_project(project: Path, dest: Path) -> tuple[int, int]:
    """Mirror the project's loadable files into <data>/mods/<folder>; returns (copied, removed)."""
    entries: dict[str, Path] = {}
    for inside, path in collect_mod_files(project, with_sources=False):
        rel = inside.split("/", 1)[1]
        entries[rel] = path
    dest.mkdir(parents=True, exist_ok=True)
    copied = 0
    removed = 0
    wanted = set(entries)
    if dest.exists():
        for existing in sorted((p for p in dest.rglob("*") if p.is_file()), key=lambda p: len(str(p)), reverse=True):
            rel = existing.relative_to(dest).as_posix()
            if rel not in wanted:
                existing.unlink()
                removed += 1
        for directory in sorted((p for p in dest.rglob("*") if p.is_dir()), key=lambda p: len(str(p)), reverse=True):
            try:
                directory.rmdir()
            except OSError:
                pass
    for rel, source in entries.items():
        target = dest / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        need_copy = True
        if target.is_file():
            try:
                if target.stat().st_size == source.stat().st_size and target.read_bytes() == source.read_bytes():
                    need_copy = False
            except OSError:
                need_copy = True
        if need_copy:
            shutil.copy2(source, target)
            copied += 1
    return copied, removed


def find_launcher() -> Path | None:
    roots = []
    if os.environ.get("CSFORGE_ROOT"):
        roots.append(Path(os.environ["CSFORGE_ROOT"]))
    roots.append(REPO_ROOT)
    for root in roots:
        for name in ("run_cs2_gc.cmd", "run_cs2_gc.sh"):
            candidate = root / name
            if candidate.is_file():
                return candidate
    return None


def snapshot_project(project: Path) -> dict[str, tuple[int, int]]:
    result: dict[str, tuple[int, int]] = {}
    for inside, path in collect_mod_files(project, with_sources=False):
        rel = inside.split("/", 1)[1]
        try:
            st = path.stat()
            result[rel] = (st.st_mtime_ns, st.st_size)
        except OSError:
            pass
    return result


def watch_loop(project: Path, dest: Path, interval: float, once: bool = False) -> int:
    last = snapshot_project(project)
    say(f"watching {project} -> {dest} (Ctrl+C to stop)")
    try:
        while True:
            time.sleep(interval)
            current = snapshot_project(project)
            changed = sorted(k for k in set(last) | set(current) if last.get(k) != current.get(k))
            if not changed:
                if once:
                    return 0
                continue
            diag = Diagnostics()
            info = checked_project(project, diag)
            if info is None or diag.errors():
                diag.print(verbose=True)
                say("change not synced: fix the errors above")
                last = current
                continue
            copied, _ = sync_project(project, dest)
            last = current
            lua_only = all(rel.startswith("scripts/") and rel.endswith(".lua") for rel in changed)
            if lua_only:
                say(f"synced {copied} file(s): Lua scripts changed, the running GC hot-reloads them")
            else:
                say(f"synced {copied} file(s): restart the game to apply content/panorama changes")
            for rel in changed[:8]:
                say(f"  {rel}")
            if once:
                return 0
    except KeyboardInterrupt:
        say("watch stopped")
        return 0


def cmd_run(args) -> int:
    project = Path(args.project or ".").resolve()
    diag = Diagnostics()
    info = checked_project(project, diag)
    if info is None or diag.errors():
        diag.print(verbose=True)
        return 1
    data_dir = Path(args.data).resolve() if args.data else DEFAULT_DATA
    data_dir.mkdir(parents=True, exist_ok=True)
    dest = data_dir / "mods" / project.name
    copied, _ = sync_project(project, dest)
    ensure_mods_enabled(data_dir)
    say(f"deployed {project.name} -> {dest} ({copied} file(s) copied)")
    say(f"mods enabled in {data_dir / 'config.txt'}")
    if args.no_launch:
        say("not launching (--no-launch)")
        return 0
    if args.watch:
        return watch_loop(project, dest, args.interval, once=False)
    launcher = find_launcher()
    if launcher is None:
        fail("run_cs2_gc.cmd / run_cs2_gc.sh not found; set CSFORGE_ROOT to the CSForge checkout or use --no-launch")
    say(f"starting {launcher}")
    extra = []
    for item in args.game_arg or []:
        extra.append(item)
    if launcher.suffix.lower() == ".cmd" and os.name == "nt":
        cmd = ["cmd", "/c", str(launcher), *extra]
    else:
        cmd = ["sh", str(launcher), *extra]
    try:
        return subprocess.run(cmd, cwd=str(launcher.parent)).returncode
    except OSError as exc:
        fail(f"couldn't start {launcher}: {exc}")


def cmd_watch(args) -> int:
    project = Path(args.project or ".").resolve()
    diag = Diagnostics()
    info = checked_project(project, diag)
    if info is None or diag.errors():
        diag.print(verbose=True)
        return 1
    data_dir = Path(args.data).resolve() if args.data else DEFAULT_DATA
    dest = data_dir / "mods" / project.name
    copied, _ = sync_project(project, dest)
    ensure_mods_enabled(data_dir)
    say(f"deployed {project.name} -> {dest} ({copied} file(s) copied)")
    if args.once:
        return 0
    return watch_loop(project, dest, args.interval, once=False)


# ---------------------------------------------------------------- new

LUA_TEMPLATE = """-- CSForge Lua mod script. Runs inside cs2_gc in a sandbox with only safe standard libraries.
-- Each call has an instruction limit. Change this file while the game runs:
-- the GC reloads scripts every second.

local coins = csforge.storage.get("coins") or 0
csforge.log("hello from {id}:", coins, "coins")

csforge.every(60, function()
    csforge.log("alive:", csforge.now(), "coins:", csforge.storage.get("coins") or 0)
end)

csforge.on("on_purchase", function(strings, numbers)
    local defIndex = numbers.def_index or 0
    -- inventory changes and storage updates from events run in a timer instead
    csforge.after(0, function()
        local current = csforge.storage.get("coins") or 0
        csforge.storage.set("coins", current + 1)
        csforge.storage.set("last_purchase_def", defIndex)
    end)
end)
"""

TEMPLATE_README = """# {id}

{description}

## Run

From a CSForge checkout (`csforge.cmd` on Windows, `./csforge` on Linux/macOS):

    csforge doctor
    csforge run
    csforge watch

`run` copies the mod to `release/cs2_gc/mods/{id}` and starts CS2 through the CSForge
launcher. Lua scripts in `scripts/*.lua` are reloaded by the running GC after an edit;
changes to content, localization or Panorama patches need a game restart.

## Package

    csforge build
    csforge publish

`build` writes `dist/{id}-<version>.zip`; `publish` also adds the archive checksum to
`dist/index.json`.
"""


def cmd_new(args) -> int:
    mod_id = args.name
    if not valid_mod_id(mod_id):
        fail(f"\"{mod_id}\" is not a valid mod id (1-64 letters, digits, '_', '-' or '.'; no spaces)")
    target = Path(args.dir).resolve() if args.dir else (Path.cwd() / mod_id)
    if target.exists() and any(target.iterdir()):
        if not args.force:
            fail(f"{target} already exists and isn't empty (use --force to replace it)")
        shutil.rmtree(target)
    target.mkdir(parents=True, exist_ok=True)
    template = args.template
    manifest = {
        "id": mod_id,
        "name": args.title or mod_id.replace("_", " ").title(),
        "author": args.author,
        "version": "0.1.0",
        "description": args.description or "A CSForge mod.",
        "api": API_VERSION,
        "enabled": True,
        "priority": 0,
    }
    files: dict[str, str] = {
        "mod.json": json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        "README.md": TEMPLATE_README.format(id=mod_id, description=manifest["description"]),
        ".gitignore": "dist/\n__pycache__/\n",
    }
    if template == "lua":
        files["scripts/main.lua"] = LUA_TEMPLATE.format(id=mod_id)
    for rel, text in files.items():
        path = target / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
    say(f"created {mod_id} in {target} ({template} template)")
    for rel in files:
        say(f"  {rel}")
    say("")
    say("next:")
    say("  csforge run      # deploy to release/cs2_gc/mods and launch CS2")
    say("  csforge doctor   # validate manifest and referenced files")
    say("  csforge watch    # sync edits (Lua hot-reloads in the running GC)")
    return 0


# ---------------------------------------------------------------- cli

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="csforge", description="CSForge mod toolkit: new, build, pack, run, watch, doctor, ids, publish")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("new", help="create a mod project from a template")
    p.add_argument("name", help="mod id, also the project folder")
    p.add_argument("--dir", help="target folder (default: ./<name>)")
    p.add_argument("--template", choices=("lua", "empty"), default="lua")
    p.add_argument("--title", help="manifest display name")
    p.add_argument("--author", default="", help="manifest author")
    p.add_argument("--description", default="", help="manifest description")
    p.add_argument("--force", action="store_true", help="replace an existing non-empty folder")
    p.set_defaults(func=cmd_new)

    p = sub.add_parser("build", help="validate a mod and build its zip in dist/")
    p.add_argument("project", nargs="?", default=".", help="mod project folder (default: current folder)")
    p.add_argument("--out", help="output folder (default: <project>/dist)")
    p.add_argument("--with-sources", action="store_true", help="include sources/ and previews/")
    p.set_defaults(func=cmd_build)

    p = sub.add_parser("pack", help="validate and pack a mod into an installable zip")
    p.add_argument("project", nargs="?", default=".", help="mod project folder (default: current folder)")
    p.add_argument("--out", help="output folder (default: <project>/dist)")
    p.add_argument("--with-sources", action="store_true", help="include sources/ and previews/")
    p.set_defaults(func=cmd_pack)

    p = sub.add_parser("run", help="deploy a mod to the data folder and launch CS2")
    p.add_argument("project", nargs="?", default=".", help="mod project folder (default: current folder)")
    p.add_argument("--data", help="cs2_gc data folder (default: release/cs2_gc)")
    p.add_argument("--no-launch", action="store_true", help="only deploy, don't start the game")
    p.add_argument("--watch", action="store_true", help="keep syncing edits after launching")
    p.add_argument("--interval", type=float, default=0.5, help="watch poll interval in seconds")
    p.add_argument("--game-arg", action="append", help="extra argument passed to run_cs2_gc (repeatable)")
    p.set_defaults(func=cmd_run)

    p = sub.add_parser("watch", help="sync project edits into the data folder")
    p.add_argument("project", nargs="?", default=".", help="mod project folder (default: current folder)")
    p.add_argument("--data", help="cs2_gc data folder (default: release/cs2_gc)")
    p.add_argument("--interval", type=float, default=0.5, help="poll interval in seconds")
    p.add_argument("--once", action="store_true", help="deploy once and exit")
    p.set_defaults(func=cmd_watch)

    p = sub.add_parser("doctor", help="check the game, data folder, mods and a project")
    p.add_argument("project", nargs="?", default=None, help="mod project folder (default: current folder if it has a manifest)")
    p.add_argument("--project", dest="project_opt", default=None, help=argparse.SUPPRESS)
    p.add_argument("--cs2", help="CS2 install folder (default: CS2_ROOT or run_cs2_gc script)")
    p.add_argument("--data", help="cs2_gc data folder (default: release/cs2_gc)")
    p.add_argument("--project-only", action="store_true", help="don't require the game or the data folder (for CI)")
    p.add_argument("--strict", action="store_true", help="treat warnings as failures")
    p.add_argument("--json", action="store_true", help="print machine-readable JSON")
    p.add_argument("--verbose", action="store_true", help="print notes")
    p.set_defaults(func=cmd_doctor)

    p = sub.add_parser("ids", help="list content.json ids and find duplicates")
    p.add_argument("project", nargs="*", help="project folders to include (default: current if it's a mod)")
    p.add_argument("--data", help="cs2_gc data folder (default: release/cs2_gc)")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_ids)

    p = sub.add_parser("publish", help="pack a mod and add its checksum to a local index")
    p.add_argument("project", nargs="?", default=".", help="mod project folder (default: current folder)")
    p.add_argument("--out", help="output folder (default: <project>/dist)")
    p.add_argument("--index", help="index file (default: <out>/index.json)")
    p.add_argument("--base-url", help="URL prefix for the archive in the index")
    p.add_argument("--signature", help="optional detached signature string stored in the index entry")
    p.add_argument("--with-sources", action="store_true")
    p.set_defaults(func=cmd_publish)

    p = sub.add_parser("install", help="install a mod and its dependencies from an index")
    p.add_argument("id", help="mod id in the index")
    p.add_argument("--version", default="*", help="exact version or version range (default: newest)")
    p.add_argument("--index", help="index file or http(s) URL (default: CSFORGE_INDEX or dist/index.json)")
    p.add_argument("--data", help="cs2_gc data folder (default: release/cs2_gc)")
    p.add_argument("--dry-run", action="store_true", help="resolve dependencies and print the plan only")
    p.add_argument("--no-deps", action="store_true", help="install only the named mod")
    p.add_argument("--force", action="store_true", help="install even if it downgrades an installed mod")
    p.set_defaults(func=cmd_install)

    p = sub.add_parser("site", help="render a static mod catalogue and mod pages from an index")
    p.add_argument("--index", help="index file (default: dist/index.json)")
    p.add_argument("--out", help="output folder (default: <index folder>/site)")
    p.set_defaults(func=cmd_site)
    return parser


def main(argv: list[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, OSError):
            pass
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "doctor" and args.project is None and args.project_opt is not None:
        args.project = args.project_opt
    return args.func(args)


# ---------------------------------------------------------------- index / install

def default_index_ref(arg_index: str | None) -> str:
    if arg_index:
        return arg_index
    env = os.environ.get("CSFORGE_INDEX")
    if env:
        return env
    return str(Path.cwd() / "dist" / "index.json")


def load_index(ref: str) -> tuple[dict, str, bool]:
    """Returns (index, base, base_is_url). base is a URL prefix or a local folder."""
    if re.match(r"^https?://", ref, re.IGNORECASE):
        try:
            with urllib.request.urlopen(ref, timeout=30) as response:
                text = response.read().decode("utf-8")
        except Exception as exc:
            fail(f"couldn't load index {ref}: {exc}")
        base = urllib.parse.urljoin(ref, ".")
        is_url = True
    else:
        path = Path(ref)
        if ref.lower().startswith("file://"):
            path = Path(urllib.parse.unquote(urllib.parse.urlparse(ref).path))
        path = path.resolve()
        try:
            text = path.read_text(encoding="utf-8-sig")
        except OSError as exc:
            fail(f"couldn't read index {path}: {exc} (pass --index)")
        base = str(path.parent)
        is_url = False
    try:
        index = json.loads(text)
    except json.JSONDecodeError as exc:
        fail(f"index doesn't parse: {exc}")
    if not isinstance(index, dict) or not isinstance(index.get("mods"), dict):
        fail("index has an unexpected shape (needs an object with a \"mods\" object)")
    return index, base, is_url


def index_lookup(index: dict) -> dict[str, tuple[str, dict]]:
    lookup: dict[str, tuple[str, dict]] = {}
    for key, entry in index["mods"].items():
        if not isinstance(entry, dict):
            continue
        canonical = entry.get("id") if isinstance(entry.get("id"), str) and entry.get("id") else key
        lookup[canonical.lower()] = (canonical, entry)
    return lookup


def sorted_versions(entry: dict) -> list[str]:
    versions = entry.get("versions", {})
    if not isinstance(versions, dict):
        return []
    parsed = [(parse_version(v), v) for v in versions if parse_version(v) is not None]
    parsed.sort(key=lambda item: (item[0], item[1]), reverse=True)
    return [v for _, v in parsed]


def resolve_plan(index: dict, root_id: str, spec: str, with_deps: bool = True) -> list[tuple[str, str, dict]]:
    lookup = index_lookup(index)
    root_key = root_id.lower()
    if root_key not in lookup:
        fail(f"mod \"{root_id}\" is not in the index")
    spec = spec or "*"
    try:
        validate_range(spec)
    except ValueError as exc:
        fail(f"bad --version range: {exc}")
    if not with_deps:
        canonical, entry = lookup[root_key]
        for ver in sorted_versions(entry):
            if matches_range(ver, spec):
                return [(canonical, ver, entry["versions"][ver])]
        fail(f"no version of \"{canonical}\" matches \"{spec}\" (available: {', '.join(sorted_versions(entry)) or 'none'})")

    last_error = ""

    def version_info(chosen: dict[str, str], cid: str, ver: str) -> dict:
        return lookup[cid][1]["versions"].get(ver, {})

    def conflict_message(chosen: dict[str, str]) -> str:
        for cid, ver in chosen.items():
            vinfo = version_info(chosen, cid, ver)
            for raw in vinfo.get("conflicts", []):
                if not isinstance(raw, str):
                    return f"{cid} {ver}: bad conflicts entry"
                try:
                    name, rng = split_dependency(raw)
                except ValueError as exc:
                    return f"{cid} {ver}: {exc}"
                other = lookup.get(name.lower())
                if other is None or other[0].lower() not in chosen:
                    continue
                ocid = other[0].lower()
                over = chosen[ocid]
                if not rng or matches_range(over, rng):
                    return f"{cid} {ver} conflicts with {name} {over}"
        return ""

    def solve(reqs: dict[str, list[tuple[str, str]]], chosen: dict[str, str]):
        nonlocal last_error
        for cid, rules in reqs.items():
            if cid not in chosen:
                continue
            ver = chosen[cid]
            for rng, who in rules:
                if rng and not matches_range(ver, rng):
                    last_error = f"{cid} {ver} doesn't satisfy {who} (wants {rng})"
                    return None
        unresolved = [cid for cid in reqs if cid not in chosen]
        if not unresolved:
            return chosen
        cid = unresolved[0]
        canonical, entry = lookup[cid]
        for ver in sorted_versions(entry):
            if any(rng and not matches_range(ver, rng) for rng, _ in reqs[cid]):
                continue
            vinfo = entry["versions"].get(ver)
            if not isinstance(vinfo, dict):
                continue
            new_reqs = {k: list(v) for k, v in reqs.items()}
            new_chosen = dict(chosen)
            new_chosen[cid] = ver
            bad = ""
            for raw in vinfo.get("depends", []):
                if not isinstance(raw, str):
                    bad = f"{canonical} {ver}: bad depends entry"
                    break
                try:
                    name, rng = split_dependency(raw)
                except ValueError as exc:
                    bad = f"{canonical} {ver}: {exc}"
                    break
                if name.lower() == CSFORGE_API_ID:
                    if rng not in ("", "*"):
                        bad = f"{canonical} {ver}: csforge_api has no version metadata"
                        break
                    continue
                other = lookup.get(name.lower())
                if other is None:
                    bad = f"{canonical} {ver} depends on \"{name}\", which is not in the index"
                    break
                ocid = other[0].lower()
                new_reqs.setdefault(ocid, []).append((rng, f"{canonical} {ver}"))
                if ocid in new_chosen and rng and not matches_range(new_chosen[ocid], rng):
                    bad = f"{canonical} {ver} wants {name} {rng}, picked {new_chosen[ocid]}"
                    break
            if bad:
                last_error = bad
                continue
            conflict = conflict_message(new_chosen)
            if conflict:
                last_error = conflict
                continue
            result = solve(new_reqs, new_chosen)
            if result is not None:
                return result
        if not last_error:
            last_error = f"no version of \"{canonical}\" matches the requirements"
        return None

    root_canonical = lookup[root_key][0]
    chosen = solve({root_key: [(spec, "requested")]}, {})
    if chosen is None:
        available = ", ".join(sorted_versions(lookup[root_key][1])) or "none"
        fail(f"can't resolve \"{root_canonical}\" {spec}: {last_error} (available: {available})")

    order: list[str] = []
    state: dict[str, int] = {}

    def visit(cid: str) -> None:
        if state.get(cid, 0) == 2:
            return
        if state.get(cid, 0) == 1:
            return
        state[cid] = 1
        ver = chosen[cid]
        vinfo = version_info(chosen, cid, ver)
        for raw in vinfo.get("depends", []):
            name, _ = split_dependency(raw)
            if name.lower() == CSFORGE_API_ID:
                continue
            other = lookup.get(name.lower())
            if other is not None and other[0].lower() in chosen:
                visit(other[0].lower())
        state[cid] = 2
        order.append(cid)

    for cid in chosen:
        visit(cid)
    return [(lookup[cid][0], chosen[cid], lookup[cid][1]["versions"][chosen[cid]]) for cid in order]


def archive_reference(version_entry: dict, base: str, base_is_url: bool) -> str:
    ref = version_entry.get("url") or version_entry.get("file")
    if not isinstance(ref, str) or not ref:
        fail("index entry has neither \"url\" nor \"file\"")
    if re.match(r"^https?://", ref, re.IGNORECASE):
        return ref
    if base_is_url:
        return urllib.parse.urljoin(base, ref)
    path = Path(ref)
    return str(path if path.is_absolute() else Path(base) / path)


def installed_records(data_dir: Path) -> list[dict]:
    mods_dir = data_dir / "mods"
    records: list[dict] = []
    if not mods_dir.is_dir():
        return records
    for child in sorted(mods_dir.iterdir(), key=lambda p: p.name.lower()):
        if not child.is_dir() or child.name.startswith(("_", ".")):
            continue
        raw: dict = {}
        if (child / "mod.json").is_file():
            try:
                loaded = json.loads((child / "mod.json").read_text(encoding="utf-8-sig"))
                if isinstance(loaded, dict):
                    raw = loaded
            except (OSError, json.JSONDecodeError):
                raw = {}
        elif (child / "mod.txt").is_file():
            try:
                root = parse_kv((child / "mod.txt").read_text(encoding="utf-8-sig", errors="replace"))
                block = root.get("mod")
                if isinstance(block, dict):
                    raw = {
                        "enabled": str(block.get("enabled", "1")) != "0",
                        "priority": int(block["priority"]) if str(block.get("priority", "0")).lstrip("-").isdigit() else 0,
                        "version": str(block.get("version", "")),
                    }
            except (OSError, ValueError):
                raw = {}
        else:
            continue
        mod_id = raw.get("id") if isinstance(raw.get("id"), str) and raw.get("id") else child.name
        version = raw.get("version") if isinstance(raw.get("version"), str) else ""
        records.append({
            "folder": child.name, "dir": child, "id": mod_id, "version": version, "raw": raw,
        })
    return records


def download_archive(ref: str, dest: Path) -> None:
    if re.match(r"^https?://", ref, re.IGNORECASE):
        try:
            with urllib.request.urlopen(ref, timeout=120) as response, open(dest, "wb") as out:
                shutil.copyfileobj(response, out)
        except Exception as exc:
            fail(f"couldn't download {ref}: {exc}")
    else:
        source = Path(ref)
        if not source.is_file():
            fail(f"archive not found: {source}")
        shutil.copyfile(source, dest)


def extract_mod_zip(zip_path: Path, extract_root: Path, expected_id: str, expected_version: str) -> tuple[Path, dict]:
    try:
        z = zipfile.ZipFile(zip_path)
    except (OSError, zipfile.BadZipFile) as exc:
        fail(f"archive doesn't open: {exc}")
    with z:
        infos = z.infolist()
        if len(infos) >= 65535:
            fail("archive has too many files")
        total = sum(info.file_size for info in infos)
        if total > ZIP_LIMIT:
            fail(f"archive unpacks to {total / 1e9:.1f} GB, more than supported")
        tops: set[str] = set()
        root_resolved = extract_root.resolve()
        for info in infos:
            raw = info.filename
            if not raw or raw.startswith("/") or "\\" in raw or ":" in raw:
                fail(f"unsafe path in archive: {raw!r}")
            parts = [part for part in raw.split("/") if part not in ("", ".")]
            if any(part == ".." for part in parts):
                fail(f"unsafe path in archive: {raw!r}")
            if not parts:
                continue
            tops.add(parts[0])
            target = extract_root.joinpath(*parts)
            if root_resolved not in target.resolve().parents and target.resolve() != root_resolved:
                fail(f"unsafe path in archive: {raw!r}")
            if info.is_dir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            with z.open(info) as source, open(target, "wb") as out:
                shutil.copyfileobj(source, out)
    if len(tops) != 1:
        fail("archive has to contain one top-level mod folder")
    folder = next(iter(tops))
    if folder.startswith(("_", ".")) or not valid_mod_id(folder):
        fail(f"archive's top folder \"{folder}\" is not a valid mod folder name")
    staged = extract_root / folder
    if not (staged / "mod.json").is_file() and not (staged / "mod.txt").is_file():
        fail("archive's top folder has no mod.json or mod.txt")
    diag = Diagnostics()
    manifest = load_manifest(staged, diag, folder)
    if manifest is None or diag.errors():
        texts = "; ".join(text for level, _, text in diag.items if level == "error")
        fail(f"archive manifest is invalid: {texts}")
    if manifest["id"].lower() != expected_id.lower():
        fail(f"archive manifest id \"{manifest['id']}\" doesn't match index id \"{expected_id}\"")
    if manifest.get("api", API_VERSION) > API_VERSION:
        fail(f"archive needs CSForge API {manifest['api']}, this csforge has API {API_VERSION}")
    if expected_version and manifest["version"] and manifest["version"] != expected_version:
        fail(f"archive manifest version \"{manifest['version']}\" doesn't match index version \"{expected_version}\"")
    return staged, manifest


def install_one(mod_id: str, version: str, version_entry: dict, base: str, base_is_url: bool,
                data_dir: Path, force: bool = False) -> str:
    mods_dir = data_dir / "mods"
    mods_dir.mkdir(parents=True, exist_ok=True)
    sha = version_entry.get("sha256")
    if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-fA-F]{64}", sha):
        fail(f"index entry {mod_id} {version} has no valid sha256")
    records = installed_records(data_dir)
    same_id = [r for r in records if r["id"].lower() == mod_id.lower()]
    if same_id and not force:
        old_ver = same_id[0]["version"]
        old_parsed = parse_version(old_ver)
        new_parsed = parse_version(version)
        if old_parsed is not None and new_parsed is not None and cmp_version(new_parsed, old_parsed) < 0:
            fail(f"{mod_id} {old_ver} is installed; refusing to downgrade to {version} without --force")

    archive_ref = archive_reference(version_entry, base, base_is_url)
    work = Path(tempfile.mkdtemp(prefix="_install-", dir=str(mods_dir)))
    try:
        archive_path = work / "archive.zip"
        download_archive(archive_ref, archive_path)
        actual_size = archive_path.stat().st_size
        if isinstance(version_entry.get("size"), int) and version_entry["size"] != actual_size:
            fail(f"{mod_id} {version}: archive size {actual_size} doesn't match index {version_entry['size']}")
        actual_sha = file_sha256(archive_path)
        if actual_sha.lower() != sha.lower():
            fail(f"{mod_id} {version}: sha256 mismatch (index {sha}, archive {actual_sha})")
        extract_dir = work / "extract"
        extract_dir.mkdir()
        staged, manifest = extract_mod_zip(archive_path, extract_dir, mod_id, version)
        folder = staged.name

        old_targets: dict[str, dict] = {}
        for record in records:
            if record["id"].lower() == mod_id.lower() or record["folder"] == folder:
                old_targets[record["folder"]] = record
        old_state = None
        if same_id:
            old_state = same_id[0]["raw"]
        elif folder in old_targets:
            old_state = old_targets[folder]["raw"]

        if (mods_dir / folder).exists() and folder not in old_targets:
            fail(f"mods\\{folder} already exists but isn't a mod; move it away first")

        if old_state and (staged / "mod.json").is_file():
            try:
                new_data = json.loads((staged / "mod.json").read_text(encoding="utf-8-sig"))
            except (OSError, json.JSONDecodeError):
                new_data = None
            if isinstance(new_data, dict):
                changed = False
                for key in ("enabled", "priority"):
                    if key in old_state:
                        new_data[key] = old_state[key]
                        changed = True
                if changed:
                    (staged / "mod.json").write_text(
                        json.dumps(new_data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n")

        trash_dir = mods_dir / "_trash"
        moved = []
        for old_folder in sorted(old_targets):
            source = mods_dir / old_folder
            if not source.is_dir():
                continue
            trash_dir.mkdir(parents=True, exist_ok=True)
            trash_dest = trash_dir / old_folder
            if trash_dest.exists():
                shutil.rmtree(trash_dest)
            shutil.move(str(source), str(trash_dest))
            moved.append(old_folder)
        destination = mods_dir / folder
        if destination.exists():
            fail(f"mods\\{folder} already exists after cleanup")
        shutil.move(str(staged), str(destination))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    detail = f"installed {manifest['id']} {manifest['version'] or version} -> mods\\{folder}"
    if moved:
        detail += f" (old: {', '.join(m + ' -> _trash' for m in moved)})"
    return detail


def cmd_install(args) -> int:
    index, base, base_is_url = load_index(default_index_ref(args.index))
    plan = resolve_plan(index, args.id, args.version, with_deps=not args.no_deps)
    data_dir = Path(args.data).resolve() if args.data else DEFAULT_DATA
    say(f"plan for {args.id} {args.version}:")
    for mod_id, version, vinfo in plan:
        deps = ", ".join(str(d) for d in vinfo.get("depends", [])) or "-"
        say(f"  {mod_id} {version}  (depends: {deps})")
    if args.dry_run:
        say("dry run: nothing installed")
        return 0
    for mod_id, version, vinfo in plan:
        detail = install_one(mod_id, version, vinfo, base, base_is_url, data_dir, force=args.force)
        say(f"  {detail}")
    say(f"installed {len(plan)} mod(s) into {data_dir / 'mods'}; restart the game to apply")
    return 0


def cmd_site(args) -> int:
    ref = args.index or str(Path.cwd() / "dist" / "index.json")
    index, base, base_is_url = load_index(ref)
    index_path = None if base_is_url else Path(base) / Path(ref).name
    out_dir = Path(args.out).resolve() if args.out else ((index_path.parent if index_path else Path.cwd()) / "site")
    (out_dir / "mods").mkdir(parents=True, exist_ok=True)
    styles = """body{font-family:system-ui,sans-serif;max-width:900px;margin:2rem auto;padding:0 1rem;color:#ddd;background:#1b1d21}
a{color:#7cc4ff}code{background:#2a2d33;padding:.1rem .3rem;border-radius:3px}
.mod{border:1px solid #343842;border-radius:8px;padding:1rem;margin:1rem 0;background:#22252b}
.muted{color:#9aa0ab} table{border-collapse:collapse;width:100%} td,th{border-bottom:1px solid #343842;padding:.4rem;text-align:left}
"""
    (out_dir / "style.css").write_text(styles, encoding="utf-8", newline="\n")
    mods = []
    for key, entry in sorted(index["mods"].items(), key=lambda item: str(item[1].get("id", item[0])).lower()):
        if isinstance(entry, dict):
            mods.append((entry.get("id", key), entry))
    cards = []
    pages = 0
    for mod_id, entry in mods:
        name = str(entry.get("name", mod_id))
        desc = str(entry.get("description", ""))
        author = str(entry.get("author", ""))
        versions = entry.get("versions", {}) if isinstance(entry.get("versions"), dict) else {}
        cards.append(
            f'<div class="mod"><h2><a href="mods/{html.escape(mod_id)}.html">{html.escape(name)}</a></h2>'
            f'<p class="muted">{html.escape(mod_id)} · {html.escape(author or "unknown author")} · '
            f'{len(versions)} version(s)</p><p>{html.escape(desc)}</p></div>')
        rows = []
        for ver in sorted_versions(entry):
            vinfo = versions.get(ver, {}) if isinstance(versions.get(ver), dict) else {}
            deps = ", ".join(str(d) for d in vinfo.get("depends", [])) or "-"
            conflicts = ", ".join(str(d) for d in vinfo.get("conflicts", [])) or "-"
            link = html.escape(str(vinfo.get("url", ""))) if vinfo.get("url") else ""
            file_text = f'<a href="{link}">{html.escape(str(vinfo.get("file", "archive")))}</a>' if link else html.escape(str(vinfo.get("file", "")))
            rows.append(
                f"<tr><td>{html.escape(ver)}</td><td>{html.escape(str(vinfo.get('published', '')))}</td>"
                f"<td>{html.escape(str(vinfo.get('api', '')))}</td><td>{html.escape(str(vinfo.get('game_build', '')) or '-')}</td>"
                f"<td>{html.escape(deps)}</td><td>{html.escape(conflicts)}</td>"
                f"<td><code>{html.escape(str(vinfo.get('sha256', '')))}</code></td><td>{file_text}</td></tr>")
        page = (
            '<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><title>' + html.escape(name) + '</title>'
            '<link rel="stylesheet" href="../style.css"></head><body>'
            f'<p><a href="../index.html">&larr; all mods</a></p><h1>{html.escape(name)}</h1>'
            f'<p class="muted">{html.escape(mod_id)} · {html.escape(author or "unknown author")}</p>'
            f'<p>{html.escape(desc)}</p>'
            '<table><thead><tr><th>version</th><th>published</th><th>api</th><th>game_build</th>'
            '<th>depends</th><th>conflicts</th><th>sha256</th><th>file</th></tr></thead><tbody>'
            + "".join(rows) + '</tbody></table>'
            f'<p class="muted">Install: <code>csforge install {html.escape(mod_id)}</code></p>'
            '</body></html>\n')
        (out_dir / "mods" / f"{mod_id}.html").write_text(page, encoding="utf-8", newline="\n")
        pages += 1
    catalog = (
        '<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><title>CSForge mods</title>'
        '<link rel="stylesheet" href="style.css"></head><body><h1>CSForge mods</h1>'
        '<p class="muted">Generated from index.json. Install with <code>csforge install &lt;id&gt;</code>.</p>'
        + "".join(cards) + '</body></html>\n')
    (out_dir / "index.html").write_text(catalog, encoding="utf-8", newline="\n")
    if index_path is not None and index_path.is_file():
        shutil.copy2(index_path, out_dir / "index.json")
    say(f"site: {out_dir / 'index.html'} ({pages} mod page(s))")
    return 0

if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
