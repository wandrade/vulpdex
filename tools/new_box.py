#!/usr/bin/env python3
"""Render a Jukeslot Home Assistant package and dashboard for one jukebox box.

Home Assistant has no substitution system of its own, so this script fills a
plain-text template and writes a self-contained package per device.

    python -I tools/new_box.py --name jukeslot-a1

Writes:
    homeassistant/packages/jukeslot_a1.yaml
    homeassistant/dashboards/jukeslot_a1_dashboard.yaml

Copy the package into the Home Assistant packages directory and restart.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEMPLATES = ROOT / "homeassistant" / "templates"
PACKAGES = ROOT / "homeassistant" / "packages"
DASHBOARDS = ROOT / "homeassistant" / "dashboards"

PACKAGE_TEMPLATE = TEMPLATES / "jukeslot_package.yaml.tmpl"
DASHBOARD_TEMPLATE = TEMPLATES / "jukeslot_dashboard.yaml.tmpl"

DEFAULT_PLAYERS = "media_player.spotify_user_a,media_player.spotify_user_b"

NAME_RE = re.compile(r"^[a-z0-9]+(?:-[a-z0-9]+)*$")


def build_tokens(name: str, display: str, players: str) -> dict[str, str]:
    prefix = name.replace("-", "_")
    ids = [p.strip() for p in players.split(",") if p.strip()]
    if not ids:
        raise SystemExit("error: --players must name at least one media_player entity")
    return {
        "@@DEVICE@@": name,
        "@@PREFIX@@": prefix,
        "@@DISPLAY@@": display,
        "@@AUTOMATION_ID@@": prefix,
        "@@PLAYERS@@": ", ".join(ids),
        "@@PLAYERS_JINJA@@": ", ".join(f"'{player}'" for player in ids),
    }


def render(template: pathlib.Path, tokens: dict[str, str]) -> str:
    text = template.read_text(encoding="utf-8")
    for token, value in tokens.items():
        text = text.replace(token, value)
    leftover = sorted(set(re.findall(r"@@[A-Z_]+@@", text)))
    if leftover:
        raise SystemExit(f"error: {template.name} left unresolved tokens: {leftover}")
    return text


def validate_yaml(path: pathlib.Path, text: str) -> None:
    try:
        import yaml
    except ImportError:
        return
    try:
        yaml.safe_load(text)
    except yaml.YAMLError as exc:
        raise SystemExit(f"error: {path.name} is not valid YAML:\n{exc}")


def write(path: pathlib.Path, text: str) -> None:
    validate_yaml(path, text)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    print(f"wrote {path.relative_to(ROOT)}")


def default_display(name: str) -> str:
    if "-" not in name:
        return "Jukeslot"
    return f"Jukeslot {name.rsplit('-', 1)[-1]}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--name",
        required=True,
        help="ESPHome device_name, for example jukeslot-a1",
    )
    parser.add_argument(
        "--display-name",
        help="human-readable label, defaults to 'Jukeslot <suffix>'",
    )
    parser.add_argument(
        "--players",
        default=DEFAULT_PLAYERS,
        help=f"comma-separated Spotify media_player entity ids (default: {DEFAULT_PLAYERS})",
    )
    args = parser.parse_args()

    name = args.name.strip()
    if not NAME_RE.match(name):
        raise SystemExit(
            f"error: --name {name!r} must be lowercase letters, digits and single"
            " hyphens, matching the ESPHome device_name"
        )

    display = args.display_name or default_display(name)
    tokens = build_tokens(name, display, args.players)
    prefix = tokens["@@PREFIX@@"]

    package = render(PACKAGE_TEMPLATE, tokens)
    write(PACKAGES / f"{prefix}.yaml", package)

    dashboard = render(DASHBOARD_TEMPLATE, tokens)
    write(DASHBOARDS / f"{prefix}_dashboard.yaml", dashboard)

    print()
    print(f"device   {name}")
    print(f"prefix   {prefix}")
    print(f"display  {display}")
    print(f"players  {tokens['@@PLAYERS@@']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
