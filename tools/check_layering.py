#!/usr/bin/env python3
"""Fail the build if a layer includes something it must not.

The rule this protects:

    core     -> OCCT / planegcs / assetlib / Eigen / stdlib only
    render   -> core + RHI
    app      -> core + render
    shell_*  -> app + its own toolkit
    proshell -> its own toolkit ONLY: it is a professional-application shell that must not
                learn what a solid is

Violating it is not a style problem. `core` is what compiles for iPadOS, what the plugin
C ABI is carved out of, and what the headless test suite exercises. A single Qt include in
`core` costs months later.

Run standalone:  python3 tools/check_layering.py .
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

SOURCE_SUFFIXES = {".h", ".hpp", ".hxx", ".c", ".cc", ".cpp", ".cxx", ".mm"}
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)

# Forbidden include prefixes per layer directory.
FORBIDDEN: dict[str, list[str]] = {
    "core": [
        "imgdiff",      # image comparison is for tests, not the product
        "libgui",       # the interface library belongs to shell_libgui alone
        "Q",            # Qt: QtCore/, QWidget, QString...
        "bgfx/", "bx/", "Diligent",
        "Metal/", "MetalKit/", "QuartzCore/",
        "vulkan/", "GL/", "GLFW/", "d3d11", "d3d12",
        "vtk", "imgui",
        "cad/render/", "cad/app/", "cad/shell",
    ],
    "render": [
        "imgdiff",      # image comparison is for tests, not the product
        "libgui",       # the interface library belongs to shell_libgui alone
        "Q",
        "cad/app/", "cad/shell",
    ],
    "app": [
        "imgdiff",      # image comparison is for tests, not the product
        "libgui",       # the interface library belongs to shell_libgui alone
        "Q",
        "bgfx/", "bx/",   # app talks to render through cad/render, not the RHI directly
        "cad/shell",
    ],
    # The C facade over core + render. May use both; may not reach a UI toolkit or the RHI,
    # because everything it exposes has to be callable from Swift and from a plugin.
    "abi": [
        "imgdiff",      # image comparison is for tests, not the product
        "libgui",       # the interface library belongs to shell_libgui alone
        "Q",
        "bgfx/", "bx/", "Diligent",
        "cad/shell",
    ],
    # modules/proshell -- the ribbon, theme, marking menu and icons, meant to be reused by an
    # application that has nothing to do with solids. Its own header says "None of them knows what
    # a solid is", and until now nothing checked: `modules/` was skipped wholesale, so one
    # `#include "cad/app/Controller.h"` would have passed CI and quietly ended its reusability.
    #
    # Domain-free means EVERY cad/ header, not a list of the ones that would hurt most.
    # The document-computing stack shared by app and abi. May use core and render -- that is its
    # whole purpose -- and may not reach UP into the application or a shell, which is what would
    # make it unusable by the C session it exists to serve.
    "runtime": [
        "imgdiff",      # image comparison is for tests, not the product
        "libgui",       # the interface library belongs to shell_libgui alone
        "Q",
        "bgfx/", "bx/", "Diligent",
        "cad/app/", "cad/shell",
    ],
    "proshell": [
        "cad/",
        "libgui",
    ],
    # The libgui shell: libgui only through its own directory, and never Qt or the RHI directly --
    # it draws through cad::render, like every other shell.
    "shell_libgui": [
        "Q",
        "bgfx/", "bx/", "Diligent",
    ],
}

# ADR 0012: above `render/`, a renderer is reached through cad/render/Renderer.h and nothing else, so
# that a machine which cannot run one renderer can be given another. Every public header that
# declares a renderer -- a class deriving IRenderer -- is forbidden in EVERY directory outside
# render/: the layers above, the shells, the tests and the spikes alike. Found, not listed, so the
# librhi and WebGPU backends are covered the day their headers exist. So is the graphics library
# itself. Finding no renderer header at all fails the check: detection broke, not a clean tree.
RENDER_PUBLIC = Path("render/include/cad/render")
RENDERER_CLASS_RE = re.compile(r"\bclass\s+\w+\s*(?:final\s*)?:\s*public\s+(?:\w+::)*IRenderer\b")
GRAPHICS_LIBRARIES = ("bgfx/", "bx/", "bimg/")


def renderer_headers(root: Path) -> list[str]:
    """Include paths ("cad/render/BgfxBackend.h") of the public headers that declare a renderer."""
    found = []
    for path in sorted((root / RENDER_PUBLIC).glob("*.h")):
        text = path.read_text(encoding="utf-8", errors="replace")
        if RENDERER_CLASS_RE.search(text):
            found.append(f"cad/render/{path.name}")
    return found


# Narrow, deliberate exemptions. Each needs a comment justifying it.
EXEMPT_FILES: set[str] = set()


def layer_of(path: Path, root: Path) -> str | None:
    try:
        rel = path.relative_to(root)
    except ValueError:
        return None
    parts = rel.parts
    if not parts:
        return None
    top = parts[0]
    if top == "core":
        return "core"
    if top == "render":
        return "render"
    if top == "app":
        return "app"
    if top == "abi":
        return "abi"
    if top == "runtime":
        return "runtime"
    if parts[:2] == ("modules", "proshell"):
        return "proshell"
    return None


def main(root_arg: str) -> int:
    root = Path(root_arg).resolve()
    violations: list[str] = []

    backends = renderer_headers(root)
    if not backends:
        print(f"Layering check broken: no header in {RENDER_PUBLIC} declares a renderer "
              "(a class deriving IRenderer), so the renderer rule would check nothing.", file=sys.stderr)
        return 1

    for path in root.rglob("*"):
        if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
            continue
        # VENDORED code only, not everything under modules/. planegcs and assetlib are third-party
        # trees we do not write; proshell is ours, and skipping the whole directory to exclude the
        # first two left the third unchecked as a side effect.
        # vcpkg too: CI checks vcpkg out INSIDE the workspace, full of bgfx's own headers, which the
        # renderer rule below (every directory outside render/) would otherwise read as ours.
        if any(part in {"build", "third_party", ".git", "vcpkg", "vcpkg_installed"} for part in path.parts):
            continue
        if any(part in {"planegcs", "assetlib"} for part in path.parts):
            continue
        rel_path = path.relative_to(root)
        if rel_path.parts and (rel_path.parts[0] in {"engine", "vcpkg_installed"} or rel_path.parts[0].startswith("build")):
            continue
        rel = str(rel_path)
        if rel in EXEMPT_FILES:
            continue
        layer = layer_of(path, root)
        above_render = rel_path.parts[:1] != ("render",)
        if layer is None and not above_render:
            continue

        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue

        if above_render:
            for inc in INCLUDE_RE.findall(text):
                if inc in backends:
                    violations.append(f"{rel}: includes the renderer header <{inc}>; reach a renderer "
                                      "through cad/render/Renderer.h (ADR 0012)")
                elif inc.startswith(GRAPHICS_LIBRARIES):
                    violations.append(f"{rel}: includes <{inc}>; only render/ talks to a graphics library")
        if layer is None:
            continue

        for inc in INCLUDE_RE.findall(text):
            for bad in FORBIDDEN.get(layer, []):
                # "Q" is a prefix rule for Qt headers, which are Q-prefixed or QtFoo/.
                if bad == "Q":
                    if re.match(r"^Q[A-Z]", inc) or inc.startswith("Qt"):
                        violations.append(f"{rel}: layer '{layer}' includes Qt header <{inc}>")
                    continue
                if inc.startswith(bad):
                    violations.append(f"{rel}: layer '{layer}' includes forbidden <{inc}>")

    if violations:
        print("Layering violations:", file=sys.stderr)
        for v in sorted(set(violations)):
            print(f"  {v}", file=sys.stderr)
        print(
            "\nSee cmake/CadLayering.cmake for the rule and why it exists.",
            file=sys.stderr,
        )
        return 1

    print("Layering OK")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "."))
