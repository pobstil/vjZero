# Safe cleanup and GitHub checkpoint

**Rule: inventory and back up first. No mass deletion.** This guide does not assume the current `~/vjZero` directory contains only current source files. It may also contain the only copies of older working builds, experimental patches, custom loops and logs.

## A. Make a private checkpoint before changing anything

```sh
cd ~
mkdir -p vjzero-private-backups
STAMP=$(date +%Y%m%d-%H%M%S)
tar -czf "vjzero-private-backups/vjZero-before-github-$STAMP.tar.gz" vjZero
sha256sum "vjzero-private-backups/vjZero-before-github-$STAMP.tar.gz"
```

Keep the backup outside the Git repository and off the device if possible. Do not commit it to GitHub.

## B. Inspect what is actually installed

```sh
dpkg-query -W -f='${Package} ${Version} ${Architecture}\n' vjzero
dpkg -L vjzero
sha256sum /usr/bin/vjzero ~/vjZero/vjzero_0.1.0~test3_arm64.deb
cat /usr/share/APPLaunch/applications/vjzero.desktop
```

Record the output in a **private** release log. Verify the current package's launcher uses a direct executable and not `--headless`.

## C. Inventory the development directory

```sh
cd ~/vjZero
find . -maxdepth 2 -type f -printf '%P\t%s bytes\n' | sort > ~/vjzero-private-backups/vjzero-inventory.txt
find . -maxdepth 2 -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.sh' \) -print0 \
  | xargs -0 -r sha256sum > ~/vjzero-private-backups/source-checksums.txt
```

Classify before moving:

| Keep in source repo | Private backup / outside repo | Archive only after verified |
|---|---|---|
| Exact tested `spike.cpp`, `vjzero_web.h`, `vjzero_runtime.h` | `config.cfg`, `keymap.cfg` containing private paths or tokens | Old numbered `spike_*.cpp`, old `vjzero_*.zip` candidates |
| One source build script and one source-to-deb script | `loops/`, `scenes/`, `mixes/` with actual media/show content | `install_app.sh` using `spike --headless` |
| Current `.desktop`, icon, docs and tests | `.deb` binaries, build logs, core dumps | Encoder I²C experiments and failed HDMI patch scripts |
| Deliberately licensed sample media only | Personal show data and token-bearing configs | Stale standalone web experiments if moved to separate vjZero Web repo |

**Do not delete** a previous source candidate until you know which one produced test2. test3 repackaged the test2 binary. If provenance is uncertain, retain the old sources in a private archive and label the GitHub source snapshot *candidate, not verified reproducer*.

## D. Create a clean GitHub working copy, not a destructive cleanup

```sh
mkdir -p ~/vjzero-github/src ~/vjzero-github/packaging ~/vjzero-github/docs
```

Copy **the selected source files** after checking which version is current. Example (adjust paths if different):

```sh
cp ~/vjZero/spike.cpp ~/vjzero-github/src/
cp ~/vjZero/vjzero_web.h ~/vjzero-github/src/
cp ~/vjZero/vjzero_runtime.h ~/vjzero-github/src/
cp ~/vjZero/vjzero.png ~/vjzero-github/packaging/
```

Place the supplied `README.md`, `docs/CURRENT_STATE.md`, `docs/CLEANUP_AND_GITHUB.md` and `.gitignore` in that clean copy. Put `tidy_vjzero_deb.sh` in `packaging/` as an **archival repack script**, not as the main source build. Move the current `build-deb.sh` only after verifying it compiles from the `src/` layout, stages no `buildmeta`, and creates correct permissions.

## E. Review before committing

```sh
cd ~/vjzero-github
git init
git status --short
git add README.md docs .gitignore src packaging
git diff --cached --stat
git diff --cached --check
```

Check for secrets and personal media before committing:

```sh
git grep -n -i -E 'password|api[_-]?key|secret|token|bearer|BEGIN .*PRIVATE KEY' -- ':!docs/*' || true
find . -type f \( -name '*.deb' -o -name '*.loop' -o -name '*.mp4' -o -name '*.log' \) -print
```

`git grep` can produce false positives from code identifiers, and it is **not** a comprehensive secret scanner. Inspect all staged files. Use `gitleaks` or an equivalent scanner if publishing publicly.

Only after inspection:

```sh
git commit -m "Document vjZero 0.1.0 test3 checkpoint"
```

Do not tag this as a fully reproducible release until source provenance and a fresh source-to-deb build are verified. A private draft repository is a sensible first checkpoint.

## F. Keep these work streams separate

- **vjZero C++ app:** rendering, runtime modes, optional device adapters, minimal control API and `.deb` packaging.
- **vjZero Web:** one standalone Studio/Remote browser app; it can be a separate GitHub Pages repository.
- **Experimental hardware:** 8Encoder and WLED work should remain on separate branches until tested.

## G. Next-release gates

1. Fresh compile from committed source matches expected behaviour on CardputerZero.
2. `.deb` built from that source, with direct Gh0st launcher and correct permissions.
3. Installed application loads XDG settings/media and survives app switching.
4. HDMI 720p60 works **without** the temporary kernel boot override.
5. Generic Pi standalone/slave smoke test.
6. Official Gh0st source and `.deb` audit.
