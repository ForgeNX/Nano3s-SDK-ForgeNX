#!/usr/bin/env bash
# Publish a ForgeNX firmware release for the Avalon Nano 3S on GitHub.
#
#   forgenx/release.sh 1.0.0
#
# Run it after ./build.sh nano3s has built the current commit. It:
#   1. checks the branch is ForgeNX and committed, and holds no private
#      or SSH keys that shouldn't be public;
#   2. finds the .aup and .kdimg.gz built from this commit;
#   3. names them forgenx-nano3s-<version>.*, and writes SHA256SUMS;
#   4. pushes the ForgeNX branch and the tag forgenx-<version>;
#   5. makes the GitHub release with the files and notes.
# It needs the GitHub CLI (gh), signed in to an account that can push to
# ForgeNX/Nano3s-SDK-ForgeNX.
set -euo pipefail

REPO="ForgeNX/Nano3s-SDK-ForgeNX"
BRANCH="ForgeNX"
CYAN=$'\033[96m'; GREEN=$'\033[92m'; RED=$'\033[38;2;255;0;128m'; OFF=$'\033[0m'
stop() { echo "${RED}STOPPED: $*${OFF}"; exit 1; }
say() { echo "${CYAN}== $* ==${OFF}"; }

VERSION="${1:-}"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || stop "give the version, such as: forgenx/release.sh 1.0.0"
TAG="forgenx-$VERSION"

cd "$(dirname "$0")/.."
SDK="$(pwd)"

say "Checking the repository"
[[ "$(git rev-parse --abbrev-ref HEAD)" == "$BRANCH" ]] || stop "not on the $BRANCH branch"
[[ -z "$(git status --porcelain --untracked-files=no --ignore-submodules=all)" ]] \
    || stop "there are uncommitted changes; commit them and build again"

# Private keys that are meant to be public: the SDK's published signing key
# and its test fixtures. Anything else would be published with the branch.
KNOWN_KEYS="apps/miner-web/tests/test_tlscert.c
apps/miner/miner_mgmt/tests/fixtures/aup-test-key.pem
apps/miner/miner_mgmt/tests/test_aup_verify.c
apps/miner/tools/aup-dev-signing-key.pem"
extra="$(git grep -l -E 'BEGIN [A-Z ]*PRIVATE KEY' | grep -vxF "$KNOWN_KEYS" || true)"
[[ -z "$extra" ]] || stop "these files hold a private key, which would be published:
$extra"
# An SSH public key in the image would let its owner log in to every Nano
# that installs this firmware.
ssh_keys="$(git grep -l -E '^(ssh-(ed25519|rsa|dss)|ecdsa-sha2-nistp[0-9]+|sk-ssh-ed25519@openssh\.com) AAAA' || true)"
[[ -z "$ssh_keys" ]] || stop "these files hold an SSH key, which every Nano with this firmware would accept:
$ssh_keys"

command -v gh >/dev/null || stop "the GitHub CLI isn't installed. Run: sudo apt install gh && gh auth login"
gh auth status >/dev/null 2>&1 || stop "the GitHub CLI isn't signed in. Run: gh auth login"
gh release view "$TAG" --repo "$REPO" >/dev/null 2>&1 && stop "release $TAG already exists on GitHub"

REMOTE=""
for r in $(git remote); do
    if git config --get "remote.$r.url" | grep -qiE "github\.com[:/]$REPO(\.git)?/?$"; then REMOTE="$r"; break; fi
done
if [[ -z "$REMOTE" ]]; then
    REMOTE="forgenx"
    git remote get-url "$REMOTE" >/dev/null 2>&1 || git remote add "$REMOTE" "https://github.com/$REPO.git"
fi

say "Finding the images built from this commit"
REV="$(git rev-parse HEAD | cut -c1-8)"
shopt -s nullglob
aups=(build/images/*_"$REV".aup)
kdimgs=(build/images/*_"$REV".kdimg.gz)
shopt -u nullglob
[[ ${#aups[@]} -gt 0 && ${#kdimgs[@]} -gt 0 ]] \
    || stop "no .aup and .kdimg.gz built from commit $REV in build/images. Run ./build.sh nano3s first"
AUP="$(ls -t "${aups[@]}" | head -1)"
KDIMG="$(ls -t "${kdimgs[@]}" | head -1)"
gzip -t "$KDIMG" || stop "$KDIMG is damaged"
echo "  $AUP"
echo "  $KDIMG"

OUT="build/release/$VERSION"
rm -rf "$OUT"
mkdir -p "$OUT"
cp "$AUP" "$OUT/forgenx-nano3s-$VERSION.aup"
cp "$KDIMG" "$OUT/forgenx-nano3s-$VERSION.kdimg.gz"
chmod u+w "$OUT"/*
( cd "$OUT" && sha256sum forgenx-nano3s-"$VERSION".aup forgenx-nano3s-"$VERSION".kdimg.gz > SHA256SUMS )
cat "$OUT/SHA256SUMS"

cat > "$OUT/notes.md" <<EOF
ForgeNX firmware for the **Avalon Nano 3S**, built from commit \`$(git rev-parse --short=8 HEAD)\` of the \`$BRANCH\` branch.

**What it adds** (on top of Scott Walter's \`nan1\` build of Canaan's open SDK):
- **Stratum V2**: pool URLs like \`stratum2+tcp://host:port/<authority key>\`, encrypted, checking the pool's key. For the ForgeNX Mesh, paste the Stratum V2 address from the engine's Mesh settings. Stratum V1 pools still work.
- **USB Ethernet**: ASIX (such as the TP-Link UE306), CDC Ethernet and NCM adapters in the USB port.
- **The ForgeNX logo** on the boot screen, wallpaper, clock face and web pages.
- **SSH by key only.**

**Which file**
- \`forgenx-nano3s-$VERSION.aup\`: for a Nano already on this firmware or the MMFP build. Upload it on the Nano's Upgrade page (\`https://<miner IP>/\`). Pools, settings and calibration are kept.
- \`forgenx-nano3s-$VERSION.kdimg.gz\`: for a Nano on Canaan's factory firmware. Unzip it and flash the \`.kdimg\` over USB with Canaan's K230 burning tool. **Flashing erases the settings and the calibration**; each work mode calibrates again (about an hour) the first time it runs.

Full instructions: https://forgenx.io/nano3s/

**Check the download:** \`sha256sum -c --ignore-missing SHA256SUMS\`

Use it at your own risk. This is a development build signed with the SDK's published key: change the web password from \`admin\` and keep the miner on a trusted network. Not made, tested or endorsed by Canaan; please don't report problems with it to Canaan. Avalon is a trademark of Canaan Creative Co., Ltd.
EOF

say "Pushing the $BRANCH branch and tag $TAG"
if git rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
    [[ "$(git rev-parse "$TAG^{commit}")" == "$(git rev-parse HEAD)" ]] \
        || stop "tag $TAG already exists on another commit"
else
    git tag -a "$TAG" -m "ForgeNX firmware $VERSION for the Avalon Nano 3S"
fi
git push "$REMOTE" "$BRANCH"
git push "$REMOTE" "$TAG"

say "Making the GitHub release"
gh release create "$TAG" --repo "$REPO" --verify-tag \
    --title "ForgeNX firmware $VERSION for the Avalon Nano 3S" \
    --notes-file "$OUT/notes.md" \
    "$OUT/forgenx-nano3s-$VERSION.aup" \
    "$OUT/forgenx-nano3s-$VERSION.kdimg.gz" \
    "$OUT/SHA256SUMS"

echo "${GREEN}Released: https://github.com/$REPO/releases/tag/$TAG${OFF}"
echo "The website's download button links to the latest release, so it now gets this one."
