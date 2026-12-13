#!/usr/bin/env python3
"""Clean-room repository audit for rise-of-the-tomb-raider-android.
Verifies no copyrighted game files, lifted C code, binaries, APKs, keystores,
private LAN IPs, or internal infrastructure names are tracked or staged in git."""
import pathlib, re, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

FORBIDDEN_EXTS = {
    ".exe", ".dll", ".pak", ".bin", ".apk", ".so", ".a", ".o", ".obj",
    ".keystore", ".jks", ".dmp", ".pdb", ".wem", ".bnk", ".tex", ".mesh",
}
FORBIDDEN_DIRS = ("build/", "work/", "out/", "third_party/", "ref/", "gen/", "jit/target/")
SECRET_PATTERNS = [
    re.compile(r"\b192\.168\.\d+\.\d+\b"),
    re.compile(r"\b10\.\d+\.\d+\.\d+\b"),
    re.compile(r"\b172\.(1[6-9]|2\d|3[01])\.\d+\.\d+\b"),
    re.compile(r"(?i)geekom|zwaetschgebox|unraid"),
    re.compile(r"BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY"),
]

def main():
    files = subprocess.check_output(
        ["git", "-C", str(ROOT), "ls-files", "--cached", "--others", "--exclude-standard"],
        text=True,
    ).splitlines()
    errs = []
    for rel in files:
        if any(rel.startswith(d) for d in FORBIDDEN_DIRS):
            errs.append(f"forbidden directory tracked/unignored: {rel}")
            continue
        p = ROOT / rel
        if not p.is_file():
            continue
        if p.suffix.lower() in FORBIDDEN_EXTS and rel != "android/gradle/wrapper/gradle-wrapper.jar":
            errs.append(f"forbidden binary/asset extension: {rel}")
            continue
        if p.stat().st_size > 2 * 1024 * 1024:
            errs.append(f"file > 2 MiB: {rel} ({p.stat().st_size} B)")
            continue
        if rel == "tools/audit_clean_tree.py":
            continue
        try:
            txt = p.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for pat in SECRET_PATTERNS:
            m = pat.search(txt)
            if m:
                errs.append(f"disallowed host/secret pattern {pat.pattern!r} in {rel}: {m.group(0)!r}")
    if errs:
        print("AUDIT FAIL:")
        for e in errs:
            print("  -", e)
        sys.exit(1)
    print(f"AUDIT PASS ({len(files)} files clean)")

if __name__ == "__main__":
    main()
