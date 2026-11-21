#!/usr/bin/env python3
"""Fixture plugin script: demonstrates that a manifest tool can call any command.

The manifest uses:  python "{{plugin_dir}}/scripts/echo.py" "{{text}}"
--plugin_dir is substituted by PluginManager, and the tool runs with cwd=plugin dir.
"""
import sys


def main() -> int:
    text = sys.argv[1] if len(sys.argv) > 1 else ""
    print(f"python-echo: {text}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
