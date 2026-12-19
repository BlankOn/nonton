#!/bin/bash
# Build the nonton Debian package into the repository directory.
set -e
cd "$(dirname "${BASH_SOURCE[0]}")"

if ! command -v dpkg-buildpackage >/dev/null 2>&1; then
    echo "Error: dpkg-buildpackage not found. Install with: sudo apt install dpkg-dev debhelper"
    exit 1
fi

rm -f ../nonton_*.deb ../nonton-dbgsym_*.deb ../nonton_*.changes ../nonton_*.buildinfo nonton_*.deb nonton-dbgsym_*.deb nonton_*.changes nonton_*.buildinfo
dpkg-buildpackage -us -uc -b
mv ../nonton_*.deb ./
mv ../nonton-dbgsym_*.deb ./ 2>/dev/null || true
mv ../nonton_*.changes ../nonton_*.buildinfo ./ 2>/dev/null || true

echo
ls -l nonton_*.deb
echo "Install with: sudo apt install ./$(ls nonton_*.deb | tail -1)"
