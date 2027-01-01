#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs host_shaders/d3d12_picture_keep.comp on the CPU: turns the GLSL into C++ and builds
picture-keep.cpp with it. python3 -I tools/xbox/tests/picture-keep.py"""

import pathlib
import re
import subprocess
import sys
import tempfile

here = pathlib.Path(__file__).resolve().parent
shader = here.parents[2] / "src/video_core/host_shaders/d3d12_picture_keep.comp"
text = shader.read_text(encoding="utf-8")
text = re.sub(r"^#version.*$", "", text, flags=re.M)
text = re.sub(r"^layout\(local_size.*$", "", text, flags=re.M)
text = re.sub(r"layout\(push_constant\) uniform \w+ \{(.*?)\n\};", r"\1", text, flags=re.S)
text = re.sub(r"layout\(std430, binding = \d+\) buffer \w+ \{\s*uint words\[\];\s*\};", "uint* words;", text)
text = re.sub(r"^layout\([^)]*\) uniform (?:writeonly restrict )?", "", text, flags=re.M)
text = re.sub(r"uint\[3\]\(([^)]*)\)", r"{\1}", text)
text = re.sub(r"(?<![\w.])(\d+\.\d+)(?![\w.])", r"\1f", text)
text = text.replace("void main()", "void main_()")
if "layout(" in text:
    sys.exit("picture-keep.py: a declaration it does not know")
with tempfile.TemporaryDirectory() as folder:
    folder = pathlib.Path(folder)
    (folder / "picture_keep_shader.inc").write_text(text, encoding="utf-8")
    subprocess.run(["g++", "-std=c++20", "-O2", "-g", "-fsanitize=address,undefined", "-Wall", "-Wextra",
                    "-I", str(folder), str(here / "picture-keep.cpp"), "-o", str(folder / "test")], check=True)
    sys.exit(subprocess.run([str(folder / "test")]).returncode)
