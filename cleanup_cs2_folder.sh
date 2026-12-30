#!/usr/bin/env bash
# A standalone invocation has no record of which session owns a file.
# Preserve pre-existing files, crash dumps and legacy inventory/mod directories.
if [[ ${1:-} != --quiet && ${1:-} != -q ]]; then
    echo "No files removed. Review any leftover launcher manually; keep data folders and crash dumps."
fi
