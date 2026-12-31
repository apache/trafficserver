#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""Serialization of staged ATS configuration into the files ATS reads."""

from __future__ import annotations

from collections.abc import Mapping
from pathlib import Path
from typing import Any
import copy

import yaml


class ATSConfigError(ValueError):
    """Report staged ATS configuration that cannot be written."""


def merge_flat_records(records: Mapping[str, Any], defaults: Mapping[str, Any] | None = None) -> dict[str, Any]:
    """Convert legacy dotted record names to a nested records.yaml mapping."""

    result: dict[str, Any] = copy.deepcopy(dict(defaults or {}))
    for original_name, value in records.items():
        name = original_name
        for prefix in ("proxy.config.", "local.config."):
            if name.startswith(prefix):
                name = name[len(prefix) :]
                break
        cursor = result
        parts = name.split(".")
        for part in parts[:-1]:
            child = cursor.setdefault(part, {})
            if not isinstance(child, dict):
                raise ATSConfigError(f"Record {original_name} conflicts with an existing scalar")
            cursor = child
        cursor[parts[-1]] = value
    return {"records": result}


def write_yaml(path: Path, document: Any) -> None:
    """Write one ATS YAML configuration document."""

    path.write_text(yaml.safe_dump(document, sort_keys=False))


def format_plugin_entry(entry: str | Mapping[str, Any]) -> str:
    """Render one ``plugin_config`` entry as a command line: the plugin followed by its arguments."""

    if isinstance(entry, str):
        return entry
    if isinstance(entry, Mapping):
        return " ".join([str(entry["name"]), *(str(argument) for argument in entry.get("args", []))])
    raise ATSConfigError(f"Unsupported plugin_config entry: {entry!r}")


def split_plugin_line(line: str) -> list[str]:
    """Split a plugin command line into the plugin path and its arguments.

    Tokens are separated by whitespace, a double-quoted token may contain
    whitespace, and ``#`` starts a comment, so lines written for the old
    plugin.config format keep the arguments they had there.

    :param line: Plugin command line.
    :returns: The plugin path followed by its arguments; empty for a blank or comment line.
    """

    tokens: list[str] = []
    index = 0
    while index < len(line):
        if line[index].isspace():
            index += 1
            continue
        if line[index] == "#":
            break
        if line[index] == '"':
            end = line.find('"', index + 1)
            if end < 0:
                tokens.append(line[index + 1 :])
                break
            tokens.append(line[index + 1 : end])
            index = end + 1
            continue
        end = index
        while end < len(line) and not line[end].isspace() and line[end] != "#":
            end += 1
        tokens.append(line[index:end])
        index = end
    return tokens


def plugin_yaml_document(entries: list[str | Mapping[str, Any]]) -> dict[str, list[dict[str, Any]]]:
    """Build the plugin.yaml document that loads the given ``plugin_config`` entries in order.

    :param entries: Plugin command lines or ``{name, args}`` mappings.
    :returns: A plugin.yaml document with one ``plugins`` entry per non-blank entry.
    """

    plugins: list[dict[str, Any]] = []
    for entry in entries:
        tokens = split_plugin_line(format_plugin_entry(entry))
        if not tokens:
            continue
        plugin: dict[str, Any] = {"path": tokens[0]}
        if len(tokens) > 1:
            plugin["params"] = tokens[1:]
        plugins.append(plugin)
    return {"plugins": plugins}
