#!/usr/bin/env bash
# Name, version, licence and source of everything the image ships, and the licence texts.
#   licenses.sh texts <dir>   in the build stage: one directory with the texts per component that does
#                             not come from an Ubuntu package, and <dir>/components.md
#   licenses.sh packages      in the runtime stage: the table of the Ubuntu packages (their texts are in
#                             /usr/share/doc/<package>/copyright)
# docker/Dockerfile runs both; the result is /usr/share/doc/mxl-decklink/THIRD_PARTY_LICENSES.md, and
# the copy of a build is THIRD_PARTY_LICENSES.md in the repository.
set -euo pipefail

if [ "$1" = packages ]; then
  printf '\n## Ubuntu packages\n\nThe licence texts are in `/usr/share/doc/<package>/copyright`, the sources on https://packages.ubuntu.com.\n\n'
  printf '| Package | Version | Source package | Licences named in its copyright file |\n| --- | --- | --- | --- |\n'
  dpkg-query -W -f '${Package}\t${Version}\t${source:Package}\n' | sort | while IFS=$'\t' read -r name version source; do
    file="/usr/share/doc/$name/copyright"
    names="$([ -e "$file" ] && sed -n 's/^License: *\([^ ].*\)$/\1/p' "$file" | tr -d '|' | sort -u | paste -sd ';' | sed 's/;/; /g' || true)"
    printf '| %s | %s | %s | %s |\n' "$name" "$version" "$source" "${names:-see the file}"
  done
  exit 0
fi

OUT="$2"
VCPKG=/tmp/mxl/build/vcpkg_installed
NMOS=/opt/nmos-cpp
MIT=/tmp/mxl/LICENSES/MIT.txt
mkdir -p "$OUT"
{
  echo "# Third-party licences"
  echo
  echo "What the container image ships beside mxl-decklink itself (MIT, \`LICENSE\`). Written by"
  echo "\`docker/licenses.sh\` while the image is built; each image has its own list in"
  echo "\`/usr/share/doc/mxl-decklink/THIRD_PARTY_LICENSES.md\`, and the texts beside it in \`/usr/share/doc/\`."
  echo
  echo "## Built from source"
  echo
  echo "| Component | Version | Licence | Source | Texts in \`/usr/share/doc/\` |"
  echo "| --- | --- | --- | --- | --- |"
} > "$OUT/components.md"

# component <directory> <name> <version> <licence> <source> <text files...>
component() {
  local dir="$1" name="$2" version="$3" licence="$4" source="$5" file
  shift 5
  if [ -z "$version" ]; then
    echo "licenses.sh: no version of $name" >&2
    exit 1
  fi
  mkdir -p "$OUT/$dir"
  for file in "$@"; do
    cp "$file" "$OUT/$dir/"
  done
  echo "| $name | $version | $licence | $source | \`$dir\` |" >> "$OUT/components.md"
}
commit() { git -C "$1" rev-parse HEAD; }
vcpkg_version() { awk -v p="$1" '$1 == "Package:" { on = $2 == p } on && $1 == "Version:" { print $2; exit }' "$VCPKG/vcpkg/status"; }
# The comment a source file starts with.
header() { sed -n '/^ *\/\*/,/\*\//p;/\*\//q' "$1" > "$2"; }

work="$(mktemp -d)"
mkdir "$work/schema" "$work/picojson" "$work/decklink"
header /src/third_party/picojson/picojson.h "$work/picojson/copyright"
header "$NMOS/Development/third_party/nlohmann/json-schema.hpp" "$work/schema/copyright"
header /src/third_party/decklink/DeckLinkAPI.h "$work/decklink/copyright"

component decklink-sdk "DeckLink SDK headers" "$(sed -n 's/.*_VERSION_STRING[^"]*"\(.*\)"$/\1/p' /src/third_party/decklink/DeckLinkAPIVersion.h)" "Blackmagic Design licence in the headers" https://www.blackmagicdesign.com/developer/ "$work/decklink/copyright"
component mxl "MXL" "$(commit /tmp/mxl)" Apache-2.0 https://github.com/dmf-mxl/mxl /tmp/mxl/LICENSE.txt
component fmt "fmt (in MXL)" "$(vcpkg_version fmt)" MIT https://github.com/fmtlib/fmt "$VCPKG/x64-linux/share/fmt/copyright"
component spdlog "spdlog (in MXL)" "$(vcpkg_version spdlog)" MIT https://github.com/gabime/spdlog "$VCPKG/x64-linux/share/spdlog/copyright"
component stduuid "stduuid (in MXL)" "$(vcpkg_version stduuid)" MIT https://github.com/mariusbancila/stduuid "$VCPKG/x64-linux/share/stduuid/copyright"
component ms-gsl "Microsoft GSL (in MXL)" "$(vcpkg_version ms-gsl)" MIT https://github.com/microsoft/GSL "$VCPKG/x64-linux/share/ms-gsl/copyright"
component libuuid "libuuid (in MXL)" "$(vcpkg_version libuuid)" BSD-3-Clause https://sourceforge.net/projects/libuuid/ "$VCPKG/x64-linux/share/libuuid/copyright"
component picojson "picojson (in MXL and in mxl-decklink)" "$(vcpkg_version picojson)" BSD-2-Clause https://github.com/kazuho/picojson "$work/picojson/copyright"
component nmos-cpp "nmos-cpp, with the AMWA NMOS JSON schemas" "$(commit "$NMOS")" Apache-2.0 https://github.com/sony/nmos-cpp "$NMOS/LICENSE" "$NMOS/NOTICE"
component jwt-cpp "jwt-cpp (in nmos-cpp)" "as in nmos-cpp" MIT https://github.com/Thalhammer/jwt-cpp "$NMOS/Development/third_party/jwt-cpp/README.md" "$MIT"
component json-schema-validator "JSON schema validator (in nmos-cpp)" "as in nmos-cpp" MIT https://github.com/pboettch/json-schema-validator "$work/schema/copyright" "$MIT"
component nlohmann-json "JSON for Modern C++ (in nmos-cpp)" "$(dpkg-query -W -f '${Version}' nlohmann-json3-dev)" MIT https://github.com/nlohmann/json /usr/share/doc/nlohmann-json3-dev/copyright
component websocketpp "WebSocket++ (in nmos-cpp)" "$(dpkg-query -W -f '${Version}' libwebsocketpp-dev)" BSD-3-Clause https://github.com/zaphoyd/websocketpp /usr/share/doc/libwebsocketpp-dev/copyright
component boost "Boost headers (in nmos-cpp)" "$(dpkg-query -W -f '${Version}' libboost1.83-dev)" BSL-1.0 https://www.boost.org /usr/share/doc/libboost1.83-dev/copyright
component vue "Vue (in the web UI)" "$(sed -n 's/^  "version": "\(.*\)",$/\1/p' /tmp/vue/package.json)" MIT https://github.com/vuejs/core /tmp/vue/LICENSE
component mxl-decklink "mxl-decklink" "$(sed -n 's/.*kVersion = "\(.*\)";/\1/p' /src/src/version.hpp)" MIT https://github.com/LeeO86/mxl-decklink /src/LICENSE
