// MSYS2 bash job scripts.
#pragma once

// All user values arrive as environment variables, never spliced into the script.
static const char* SCRIPTS[] = {
    // build: update in place when the settings match the last build (incremental make), else a fresh
    // clone next to the target. Local changes are stashed and old folders renamed, never deleted.
    R"sh(set -e
set -f
set -o pipefail
target=$(cygpath -u "$L_DIR"); tmp="$target.launcher-tmp"
stamp=".git/sm64launcher-stamp"
apply_patches() {
  local IFS='|' p
  for p in $L_PATCHES; do
    echo "== Applying patch $p"
    git apply --ignore-whitespace "$(cygpath -u "$p")" || { echo "PATCH FAILED: $p (untick it or use one made for this repository)"; exit 3; }
  done
}
copy_roms() {
  [ -z "$L_ROM_US" ] || cp "$(cygpath -u "$L_ROM_US")" baserom.us.z64
  [ -z "$L_ROM_JP" ] || cp "$(cygpath -u "$L_ROM_JP")" baserom.jp.z64
}
# Writes the small files make would create for each ordinary texture with one program per texture, all
# at once. Anything not handled here is left to make.
prebuild_textures() {
  case " $L_FLAGS " in *" EXTERNAL_DATA=1 "*) ;; *) return 0;; esac
  grep -A1 -F '$(BUILD_DIR)/%: %.png' Makefile | grep -qF '$(ZEROTERM) "$(patsubst %.png,%,$^)" > $@' || return 0
  local args
  args=$(sed -n 's/^DUMMY != \.\/extract_assets\.py \(.*\) >&2.*/\1/p' Makefile | sed "s/\$(VERSION)/$L_REGION/")
  [ -n "$args" ] || return 0
  ./extract_assets.py $args || return 0
  python3 - "build/${L_REGION}_pc" <<'PY' || true
import os, sys
build = sys.argv[1]
make = open('Makefile', encoding='utf-8', errors='replace').read()
for top in ('actors', 'levels', 'textures'):
    for root, _, files in os.walk(top):
        for f in files:
            stem = root.replace(os.sep, '/') + '/' + f[:-4]
            # .ci4/.ci8, skyboxes, the cake picture and files the Makefile names are made another way.
            if not f.endswith('.png') or stem.endswith(('.ci4', '.ci8')) \
                    or stem.startswith(('textures/skyboxes/', 'textures/ipl3_raw/', 'levels/ending/cake')) or '/' + stem + ':' in make \
                    or '/' + stem + '.inc.c:' in make:
                continue
            out, data = build + '/' + stem, stem.encode() + b'\0'
            age = os.path.getmtime(stem + '.png')
            os.makedirs(os.path.dirname(out), exist_ok=True)
            for path, content, step in ((out, data, 'printf'), (out + '.inc.c', ''.join('0x%X,' % c for c in data).encode(), 'hexdump')):
                if not os.path.exists(path) or os.path.getmtime(path) < age:
                    with open(path, 'wb') as h:
                        h.write(content)
                    print(step, stem)
PY
}
compile() {
  # The stock Makefile starts one "echo" per texture; process creation is very slow on Windows.
  sed -i -E '/-exec echo "[^"]*\{\}[^"]*"/{s/\{\}/%p/g;s/-exec echo "([^"]*)"/-printf "\1\\n"/;s/ \\;[[:space:]]*$//}' Makefile
  # One Python start per texture and sound just to add a NUL byte; the shell's printf does the same.
  sed -i "s|^ZEROTERM = .*|ZEROTERM = printf '%s\\\\0'|" Makefile
  # A second process per texture only to end the generated include with a newline, which C does not need.
  sed -i '/^\techo >> \$@[[:space:]]*$/d' Makefile
  jobs="-j$(nproc)"
  case " $L_FLAGS " in *" -j"*) jobs="";; esac
  export CMAKE_BUILD_PARALLEL_LEVEL=$(nproc)  # the Makefile builds APCpp on a single core otherwise
  # ccache keeps compiled objects: a later full rebuild reuses those whose source did not change.
  # A copy of ccache named like a compiler stands in for it; the folder is ignored so renaming it still hits.
  if [ -x /mingw64/bin/ccache.exe ]; then
    local wrap=/tmp/sm64launcher-ccache n
    mkdir -p "$wrap"
    for n in gcc g++ cc; do cp -u /mingw64/bin/ccache.exe "$wrap/$n.exe"; done
    # Only if it actually runs here; otherwise compile without it.
    if "$wrap/gcc.exe" --version >/dev/null 2>&1; then
      export PATH="$wrap:$PATH" CCACHE_NOHASHDIR=1 CCACHE_BASEDIR="$(cygpath -m "$PWD")"
    fi
  fi
  echo "== Compiling"
  # The Makefile builds its tools on one core. If this fails, it just builds them itself.
  make -s -C tools $jobs CC=gcc CXX=g++ >/dev/null 2>&1 || make -s -C tools clean >/dev/null 2>&1 || true
  prebuild_textures
  buildlog=$(mktemp)
  if ! make $jobs $L_FLAGS VERSION="$L_REGION" 2>&1 | tee "$buildlog"; then
    grep -q "Failed to open baserom.jp.z64" "$buildlog" && exit 6
    exit 1
  fi
  set +f
  ls "build/${L_REGION}_pc"/sm64*.exe >/dev/null || { echo "make finished but produced no game exe"; exit 1; }
  # Window icon of the game. strip first: Windows' resource update breaks an exe with debug data.
  # Done on a copy, so a failure leaves the game as make built it.
  local exe
  for exe in "build/${L_REGION}_pc"/sm64*.exe; do
    [ -f "$L_ICON" ] || break
    cp "$exe" "$exe.icon" && strip "$exe.icon" && "$(cygpath -u "$L_SELF")" --seticon "$L_ICON" "$(cygpath -w "$exe.icon")" \
      && mv -f "$exe.icon" "$exe" || { rm -f "$exe.icon"; echo "Could not set the game icon."; }
  done
  set -f
}
pstamp=".git/sm64launcher-patches"
# Patches that edit the Makefile change how everything is compiled: make cannot see that.
makefile_patches() {
  local IFS='|' p
  for p in $L_PATCHES; do
    p=$(cygpath -u "$p")
    ! grep -q '^diff --git a/Makefile ' "$p" || sha1sum < "$p"
  done
}
update_in_place() {
  cd "$target"
  git config --global --get-all safe.directory | grep -qxF "$target" || export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'
  echo "== Updating in place ($L_REPO $L_BRANCH)"
  git fetch --depth=1 -- "$L_REPO" "${L_BRANCH:-HEAD}"
  new=$(git rev-parse FETCH_HEAD)
  if [ "$new" != "$(git rev-parse HEAD)" ] || [ "$(sed -n 1p "$pstamp" 2>/dev/null)" != "$L_PKEY" ]; then
    [ "$(sed -n '2,$p' "$pstamp" 2>/dev/null)" = "$(makefile_patches)" ] || { echo "A patch that edits the Makefile changed."; return 1; }
    echo "dirty" > "$pstamp.new"; mv "$pstamp" "$pstamp.old" 2>/dev/null || true
    added=$(git ls-files --others --exclude-standard)
    export GIT_AUTHOR_NAME=launcher GIT_AUTHOR_EMAIL=launcher@localhost GIT_COMMITTER_NAME=launcher GIT_COMMITTER_EMAIL=launcher@localhost
    git stash push -u -m "sm64launcher $(date +%F_%T)"
    git submodule foreach -q --recursive 'git stash push -q -m sm64launcher'
    git reset -q --keep "$new"
    git submodule update -q --init --recursive --depth=1
    apply_patches
    # Objects that include a header a removed patch had added would stop make.
    set +f
    printf '%s\n' "$added" | while IFS= read -r f; do
      [ -n "$f" ] && [ ! -e "$f" ] || continue
      grep -rlF --include='*.d' "$f" build 2>/dev/null | while IFS= read -r d; do rm -f "$d" "${d%.d}.o"; done || true
    done
    # zip only adds: rebuild the base pack so removed textures do not stay in it.
    rm -f "build/${L_REGION}_pc/res/base.zip" "build/${L_REGION}_pc/basepack.lst"
    set -f
  fi
  copy_roms
  # CMake refuses a cache created under another path (the folder is renamed after a fresh build).
  cache=lib/APCpp/build/CMakeCache.txt
  if [ -f "$cache" ] && ! grep -qiF "CMAKE_CACHEFILE_DIR:INTERNAL=$(cygpath -m "$PWD")/lib/APCpp/build" "$cache"; then
    rm -rf lib/APCpp/build
  fi
  compile
  { echo "$L_PKEY"; makefile_patches; } > "$pstamp"
  rm -f "$pstamp.new" "$pstamp.old"
}
if [ -f "$target/$stamp" ] && [ "$(cat "$target/$stamp")" = "$L_KEY" ] && [ -f "$target/$pstamp" ]; then
  set +e
  (set -e; update_in_place)
  rc=$?
  set -e
  case $rc in 0|3|6) exit $rc;; esac
  echo "== Updating in place was not possible; building from scratch"
  cd /
fi
mkdir -p "$(dirname "$target")"
# Leftovers of a stopped build can be locked for a moment; if they stay, work next to them.
rm -rf "$tmp" 2>/dev/null || { sleep 5; rm -rf "$tmp"; } || tmp="$tmp-$(date +%s)"
# The current build already holds the code and submodules: copy its git data and fetch only what is new.
reuse_clone() {
  [ "$(git -c safe.directory='*' -C "$target" config remote.origin.url 2>/dev/null)" = "$L_REPO" ] || return 1
  mkdir -p "$tmp" && cp -r "$target/.git" "$tmp/.git" && cd "$tmp" || return 1
  rm -f .git/sm64launcher-*
  git reset -q --hard && git fetch -q --depth=1 -- "$L_REPO" "${L_BRANCH:-HEAD}" && git reset -q --hard FETCH_HEAD &&
    git submodule update -q --init --recursive --depth=1 --force
}
echo "== Downloading $L_REPO ($L_BRANCH)"
if ! reuse_clone; then
  cd /
  rm -rf "$tmp" || tmp="$tmp-$(date +%s)"
  git clone --recursive --depth=1 ${L_BRANCH:+-b "$L_BRANCH"} -- "$L_REPO" "$tmp"
  cd "$tmp"
fi
copy_roms
apply_patches
# Extracting from the ROM is slow: take over what the current build already has (make extracts the rest).
if [ -f "$target/.assets-local.txt" ]; then
  echo "== Reusing files extracted from the ROM"
  (cd "$target" && { echo .assets-local.txt; tail -n +3 .assets-local.txt; } | tr -d '\r' | tar -cf - --ignore-failed-read -T - 2>/dev/null) | tar -xf - --skip-old-files || rm -f .assets-local.txt
fi
compile
echo "$L_KEY" > "$stamp"
{ echo "$L_PKEY"; makefile_patches; } > .git/sm64launcher-patches
cd /
if [ -e "$target" ]; then
  old="$target.old-$(date +%Y%m%d-%H%M%S)"
  mv "$target" "$old" || { echo "Cannot replace the current build. Close the game and retry."; exit 4; }
  for d in res dynos; do
    if [ -d "$old/build/${L_REGION}_pc/$d" ]; then
      mkdir -p "$tmp/build/${L_REGION}_pc/$d"
      cp -rn "$old/build/${L_REGION}_pc/$d/." "$tmp/build/${L_REGION}_pc/$d/"
    fi
  done
  echo "Previous build kept in $old"
fi
mv "$tmp" "$target"
# CMake stored the temporary folder name; rewrite it (keeping timestamps) so APCpp is not rebuilt.
# One Python process: touch and sed once per file cost more than a minute on Windows.
python3 - "$target/lib/APCpp/build" "${tmp##*/}" "${target##*/}" <<'PY' || true
import os, sys
top, old, new = sys.argv[1], sys.argv[2].encode(), sys.argv[3].encode()
for root, _, files in os.walk(top):
    for name in files:
        path = os.path.join(root, name)
        with open(path, 'rb') as f:
            data = f.read()
        if old in data and b'\0' not in data:
            times = os.stat(path)
            with open(path, 'wb') as f:
                f.write(data.replace(old, new))
            os.utime(path, ns=(times.st_atime_ns, times.st_mtime_ns))
PY
)sh",
    // update check
    R"sh(set -e
remote=$(git ls-remote -- "$L_REPO" "refs/heads/${L_BRANCH}" | cut -f1)
[ -n "$remote" ] || { echo "Branch $L_BRANCH not found on $L_REPO"; exit 2; }
local=$(git -c safe.directory='*' -C "$(cygpath -u "$L_DIR")" rev-parse HEAD)
echo "installed $local"
echo "latest    $remote"
[ "$local" = "$remote" ] || exit 10
)sh",
    // check requirements
    R"sh(missing=""
for p in $L_PACKAGES; do pacman -Q "$p" >/dev/null 2>&1 || missing="$missing $p"; done
[ -z "$missing" ] || { echo "Missing packages:$missing"; exit 5; }
echo "All packages installed."
)sh",
    // install requirements
    R"sh(pacman -S --needed --noconfirm $L_PACKAGES)sh",
    // download a patch repository (every branch) and keep the patches that apply to the game code
    R"sh(set -e
git() { command git -c safe.directory='*' "$@"; }
out=$(cygpath -u "$L_DIR"); cache=$(cygpath -u "$L_CACHE")
pdir="$cache/$(basename "$L_REPO" .git)"; gdir="$cache/game-$(basename "$out")"
mkdir -p "$cache"
[ -d "$pdir/.git" ] || git clone -q --depth=1 -- "$L_REPO" "$pdir"
git -C "$pdir" fetch -q --depth=1 --prune origin '+refs/heads/*:refs/remotes/origin/*'
echo "Getting the game code to test the patches against..."
[ -d "$gdir/.git" ] || git clone -q --depth=1 --branch "$L_BRANCH" -- "$L_GAME" "$gdir"
git -C "$gdir" fetch -q --depth=1 origin "$L_BRANCH"
git -C "$gdir" reset -q --hard FETCH_HEAD
git -C "$gdir" submodule update -q --init --recursive --force --depth=1
git -C "$gdir" clean -qfdx; git -C "$gdir" submodule foreach -q --recursive 'git clean -qfdx'
rm -rf "$out.new"; mkdir -p "$out.new"
branches=$(git -C "$pdir" for-each-ref --format='%(refname:lstrip=3)' refs/remotes/origin | grep -v '^HEAD$')
total=0; for b in $branches; do total=$((total+$(git -C "$pdir" ls-tree -r --name-only "origin/$b" | grep -c '\.patch$' || true))); done; i=0
# the version's own branch first: it wins when two branches have a patch of the same name
for b in $L_PREF $branches; do
  git -C "$pdir" rev-parse -q --verify "origin/$b" >/dev/null || continue
  for f in $(git -C "$pdir" ls-tree -r --name-only "origin/$b" | grep '\.patch$' || true); do
    n=$(basename "$f"); i=$((i+1)); echo "STEP $i $total"
    [ ! -f "$out.new/$n" ] || continue
    git -C "$pdir" show "origin/$b:$f" > "$out.new/$n.try"
    if git -C "$gdir" apply --check --ignore-whitespace "$out.new/$n.try" 2>/dev/null; then
      mv "$out.new/$n.try" "$out.new/$n"; echo "fits      $n ($b)"
    elif [ -f "$out/$n" ] || [ "$b" = "$L_PREF" ]; then
      mv "$out.new/$n.try" "$out.new/$n"; echo "$n" >> "$out.new/broken.txt"; echo "OUTDATED  $n ($b)"
    else rm "$out.new/$n.try"; echo "does not  $n ($b)"; fi
  done
done
rm -rf "$out"; mv "$out.new" "$out"
rm -f "$cache/marks-$(basename "$out").txt"
)sh",
    // apply the ticked patches together, in build order, on a clean copy of the game code
    R"sh(set -e
git() { command git -c safe.directory='*' "$@"; }
gdir=$(cygpath -u "$L_CACHE")/game-$L_KEY
mkdir -p "$(dirname "$gdir")"
if [ ! -d "$gdir/.git" ]; then
  git clone -q --depth=1 --branch "$L_BRANCH" -- "$L_GAME" "$gdir"
  git -C "$gdir" submodule update -q --init --recursive --force --depth=1
fi
git -C "$gdir" reset -q --hard
git -C "$gdir" clean -qfdx; git -C "$gdir" submodule foreach -q --recursive 'git clean -qfdx'
cd "$gdir"
clean() {
  git reset -q --hard; git clean -qfdx
  git submodule foreach -q --recursive 'git reset -q --hard; git clean -qfdx'
}
# files a patch writes, to compare only patches that can clash
files() { sed -n 's#^+++ b/\([^[:cntrl:]]*\).*#\1#p' "$(cygpath -u "$1")" | sort -u; }
put() { git apply --ignore-whitespace "$(cygpath -u "$1")" 2>/dev/null; }
ok=(); failed=(); IFS='|'
list=($L_PATCHES); n=0
marks=$(cygpath -u "$L_CACHE")/marks-$L_KEY.txt; : > "$marks"
mark() { printf '%s|%s\n' "$1" "$2" >> "$marks"; }
# usual case: everything fits, and one command says so
all=(); for p in $L_PATCHES; do all+=("$(cygpath -u "$p")"); done
# not --check: it tests every file against the untouched code and misses conflicts between them
if git apply --ignore-whitespace "${all[@]}" 2>/dev/null; then
  for p in $L_PATCHES; do echo "OK        $(basename "$p")"; done; exit 0
fi
clean
for p in $L_PATCHES; do
  n=$((n+1)); echo "STEP $n ${#list[@]}"
  if put "$p"; then echo "OK        $(basename "$p")"; ok+=("$p")
  else echo "FAILED    $(basename "$p")"; failed+=("$p"); fi
done
[ ${#failed[@]} != 0 ] || exit 0
echo "Looking for the patches that clash..."
n=0
for p in "${failed[@]}"; do
  n=$((n+1)); echo "STEP $n $((${#failed[@]}+1))"
  found=0
  mine=$(files "$p")
  for q in "${ok[@]}"; do
    [ -n "$(comm -12 <(printf '%s\n' "$mine") <(files "$q"))" ] || continue
    clean; put "$q" || continue
    if ! put "$p"; then echo "CONFLICT  $(basename "$p")  <->  $(basename "$q")"; found=1
      mark "$p" "Conflicts with $(basename "$q" .patch)"; mark "$q" "Conflicts with $(basename "$p" .patch)"; fi
  done
  if [ $found = 0 ]; then
    clean
    if put "$p"; then echo "CONFLICT  $(basename "$p")  <->  several of the other patches together"; mark "$p" "Conflicts with several ticked patches"
    else echo "CONFLICT  $(basename "$p") does not apply even alone"; mark "$p" "Does not fit the current game version"; fi
  fi
done
clean
exit 3
)sh",
};
static const wchar_t* PACKAGES =
    L"git make python unzip mingw-w64-x86_64-gcc mingw-w64-x86_64-SDL2 mingw-w64-x86_64-glew "
    L"mingw-w64-x86_64-cmake mingw-w64-x86_64-python mingw-w64-x86_64-ccache";

