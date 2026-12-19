#!/usr/bin/env python3
"""Reject private paths, secrets, firmware artifacts, and binaries in this public source tree."""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAX_FILE_BYTES = 256 * 1024
BLOCKED_SUFFIXES = {
    ".7z", ".a", ".bin", ".bi", ".dll", ".exe", ".gz", ".hif",
    ".img", ".key", ".nlb", ".o", ".p12", ".pem", ".pfx", ".pyc", ".raw",
    ".rom", ".so", ".tar", ".wasm", ".wlm", ".zplugin", ".z63diff", ".zip",
}
PATTERNS = (
    ("windows_host_path", re.compile(r"(?<![A-Za-z])[C-Z]:\\")),
    ("posix_host_path", re.compile(r"(?<!<)/(?:Users|home|root)/")),
    ("msys_host_path", re.compile(r"(?i)/(?:c|mnt/c)/(?:Users|WorkSpace)/")),
    ("firmware_filename", re.compile(r"(?i)\b(?:eg|stock-eg|eg2010_0200i1)\.bi\b")),
    ("firmware_hash", re.compile(r"(?i)236bbd87[0-9a-f]*")),
    ("private_key", re.compile(r"-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----")),
    ("github_token", re.compile(r"\b(?:ghp_|github_pat_)[A-Za-z0-9_]{16,}\b")),
    ("api_token", re.compile(r"\bsk-[A-Za-z0-9_-]{16,}\b")),
    ("aws_key", re.compile(r"\bAKIA[0-9A-Z]{16}\b")),
    ("secret_assignment", re.compile(
        r"(?i)\b(?:password|passwd|secret|api[_-]?key|access[_-]?token)\b"
        r"\s*[:=]\s*[\"'][^\"'\s]{8,}[\"']")),
    ("private_domain", re.compile(
        r"(?i)\b(?:[a-z0-9-]+\.(?:local|lan|internal)|localhost|home\.arpa)\b")),
    ("private_ip", re.compile(
        r"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|"
        r"192\.168\.\d{1,3}\.\d{1,3}|"
        r"172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b")),
)


def files():
    for path in sorted(ROOT.rglob("*")):
        if any(part in {".git", "build", "__pycache__", ".venv"} for part in path.parts):
            continue
        if path.name == ".DS_Store" and not path.is_symlink():
            continue
        if path.resolve() == Path(__file__).resolve():
            continue
        yield path


def main() -> int:
    findings = []
    scanned = 0
    for path in files():
        if not path.is_file():
            continue
        relative = path.relative_to(ROOT).as_posix()
        if path.is_symlink():
            findings.append((relative, 0, "symlink", ""))
            continue
        if path.suffix.lower() in BLOCKED_SUFFIXES:
            findings.append((relative, 0, "blocked_binary_or_secret_extension", ""))
            continue
        data = path.read_bytes()
        if len(data) > MAX_FILE_BYTES:
            findings.append((relative, 0, "file_too_large", f"{len(data)} bytes"))
            continue
        if b"\x00" in data:
            findings.append((relative, 0, "binary_content", ""))
            continue
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            findings.append((relative, 0, "non_utf8_content", ""))
            continue
        scanned += 1
        for number, line in enumerate(text.splitlines(), 1):
            for name, pattern in PATTERNS:
                if pattern.search(line):
                    findings.append((relative, number, name, line.strip()))
    if findings:
        for relative, number, name, line in findings:
            location = f"{relative}:{number}" if number else relative
            print(f"{location}: {name}: {line}", file=sys.stderr)
        print(f"sanitization failed: {len(findings)} finding(s)", file=sys.stderr)
        return 1
    print(
        f"sanitization passed: 0 violations across {scanned} UTF-8 text files "
        "(private paths, secrets, firmware references, large binaries)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
