"""Check all pairs of generated SemVer precedence vectors with real dpkg."""
import itertools
import subprocess
import sys

vectors = subprocess.check_output(
    [sys.argv[1], "--dpkg-vectors"], text=True).splitlines()
for version in vectors:
    subprocess.run([sys.argv[2], "--validate-version", version], check=True)
for left, right in itertools.combinations(vectors, 2):
    subprocess.run([sys.argv[2], "--compare-versions", left, "lt", right], check=True)

print(f"dpkg agreed on {len(vectors) * (len(vectors) - 1) // 2} pairs")
