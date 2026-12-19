#!/bin/sh
# Runs the locally installed Nonton build (from ./_install) with its own profile.
# The whitelist comes from Kancil (kancild on the system D-Bus). For development:
#   KANCIL_BUS=session      use the Kancil dev daemon (make run-dev in kancil-service)
#   NONTON_WHITELIST=path   use a local whitelist file instead of Kancil
#   NONTON_WEB_DIR=path     load the page from the source tree, no rebuild needed
#   NONTON_DEVTOOLS=1       enable the web inspector
#   NONTON_DEBUG=1          print messages from the page
here=$(cd "$(dirname "$0")" && pwd)
prefix="$here/_install"
export XDG_DATA_DIRS="$prefix/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export GSETTINGS_SCHEMA_DIR="$prefix/share/glib-2.0/schemas"
mkdir -p "$here/.profile"
exec "$prefix/bin/nonton" --profile="$here/.profile" "$@"
