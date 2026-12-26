"""
PlatformIO pre-build script: link a TrueType family into the firmware image.

Does nothing unless the environment sets `custom_embedded_font_dir`, so the
environments in platformio.ini (and every published release) carry no such font.
Meant for private builds with a font whose license forbids redistribution: set
the option in the gitignored platformio.local.ini, never in platformio.ini.
See docs/contributing/touch-and-ui.md.

The directory name is the family name. Files are matched by the end of their
name: Regular (required), Bold, Italic or RegularItalic, BoldItalic.
"""

import hashlib
import os
import shutil

Import("env")  # noqa: F821

# Longest suffix first: "BoldItalic" and "RegularItalic" also end in "Italic".
# The value is the TtfEpdFont style role.
SUFFIXES = (("regularitalic", 2), ("bolditalic", 3), ("regular", 0), ("italic", 2), ("bold", 1))


def style_of(filename):
    stem, ext = os.path.splitext(filename.lower())
    if ext not in (".ttf", ".otf"):
        return None
    return next((role for suffix, role in SUFFIXES if stem.endswith(suffix)), None)


def embed(font_dir):
    if not os.path.isdir(font_dir):
        raise RuntimeError(f"embed_font: no such directory: {font_dir}")
    family = os.path.basename(os.path.normpath(font_dir))
    faces = {}
    for filename in sorted(os.listdir(font_dir)):
        role = style_of(filename)
        if role is None:
            continue
        if role in faces:
            raise RuntimeError(f"embed_font: {faces[role]} and {filename} are the same style")
        faces[role] = filename
    if 0 not in faces:
        raise RuntimeError(f"embed_font: no *Regular.ttf in {font_dir}")

    # Copy the files next to the generated source: the assembler cannot open
    # paths with characters outside the Windows code page.
    out_dir = os.path.join(env.subst("$PROJECT_WORKSPACE_DIR"), "embedded_font", env["PIOENV"])  # noqa: F821
    os.makedirs(out_dir, exist_ok=True)
    lines = ["  .section .rodata.embedded_font,\"a\""]
    for role in range(4):
        lines += ["  .balign 4", f"  .global embedded_font_{role}_start", f"embedded_font_{role}_start:"]
        if role in faces:
            copy = os.path.join(out_dir, f"{role}.font")
            shutil.copyfile(os.path.join(font_dir, faces[role]), copy)
            with open(copy, "rb") as f:
                digest = hashlib.sha256(f.read()).hexdigest()
            # The digest makes SCons reassemble when only the font changed.
            lines += [f"  /* {digest} */", '  .incbin "{}"'.format(copy.replace("\\", "/"))]
        lines += [f"  .global embedded_font_{role}_end", f"embedded_font_{role}_end:"]
    with open(os.path.join(out_dir, "embedded_font.S"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")

    env.Append(CPPDEFINES=[("CROSSPOINT_EMBEDDED_FONT_FAMILY", env.StringifyMacro(family))])  # noqa: F821
    env.BuildSources(os.path.join("$BUILD_DIR", "embedded_font"), out_dir)  # noqa: F821
    print(f"embed_font: {family} ({len(faces)} styles) is linked into this image. Do not publish it.")


configured_dir = env.GetProjectOption("custom_embedded_font_dir", "")  # noqa: F821
if configured_dir:
    embed(configured_dir)
