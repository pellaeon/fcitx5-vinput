# Ubuntu 26.04 packages on git.pell.tw

This fork builds the full `fcitx5-vinput` package, including the bundled
sherpa-onnx runtime for offline recognition, on **Ubuntu 26.04 (resolute), amd64**.
Speech recognition models are downloaded separately by the application.
Ubuntu 24.04 PPA packages have different Qt library dependencies and should not
be used on Ubuntu 26.04.

## Gitea setup

1. Enable repository Actions in `codex/fcitx5-vinput` (already enabled when this
   repository was created).
2. Make an amd64 Linux runner available to the repository. It must support Docker
   job containers and reach Ubuntu repositories, GitHub action/runtime downloads,
   and `https://git.pell.tw`. The default runner label is `ubuntu-latest`; set the
   repository Actions variable `UBUNTU26_RUNNER` to your runner's label if needed.
   All jobs explicitly use the `ubuntu:26.04` container image.
3. Create a Gitea personal access token for `codex` with **`write:package`** scope
   and save it as the repository Actions secret **`APT_PUBLISH_TOKEN`**. Do not put
   it in Git or workflow variables. The automatic Actions job token is not used
   for package publication.
4. Push or rerun the `ci/ubuntu26-apt` branch build. Check that both `build` and
   `install` pass before marking PR #1 ready and merging it into `main`.
   Publication is skipped for branch and pull request runs.
5. Merging to `main` builds, installs, and publishes automatically. Later pushes
   to `main`, or manual **Ubuntu 26.04 APT package** runs on `main`, do the same.

Workflow: `.gitea/workflows/ubuntu26-apt.yml`.
Build helper: `scripts/gitea-build-ubuntu26.sh`.
The workflow uses pinned action commits and the artifact v3 API for Gitea runner
compatibility. The original GitHub workflows remain for upstream history;
the Gitea workflow lives in `.gitea/workflows`.

## Publication and validation

The build uses Ubuntu's own development packages, disables CMake's fallback
dependency fetches, and downloads the sherpa-onnx runtime with upstream's pinned
SHA-256 check. It runs CTest and generates the Debian package with CPack's
`dpkg-shlibdeps` integration. It rejects the incompatible
`libqt6gui6t64`, `libqt6network6t64`, and `libqt6widgets6t64` dependencies.

A separate clean Ubuntu 26.04 container verifies the artifact checksum, installs
the `.deb` with APT, and checks the daemon's shared libraries. Only after these
jobs pass does a separate publishing job receive the package token. That job
downloads the tested artifact without checking out or executing source code.

Versions have the form `2.4.0-1gitea<RUN>.<ATTEMPT>~resolute1`, using the version
from `VERSION`. Run and attempt numbers distinguish rebuilds; duplicate versions
fail instead of deleting or replacing published packages. Workflow artifacts
expire after seven days. Published APT packages are retained in Gitea.

Packages are uploaded to:

```text
https://git.pell.tw/api/packages/codex/debian/pool/resolute/main/upload
```

Gitea generates and signs the APT repository metadata using its registry key.
The archive's distribution is `resolute`, component is `main`, and architecture
is `amd64`. No package or APT index is available until the first publication
succeeds. Packages appear under <https://git.pell.tw/codex/-/packages>.

## Install after the first successful publication

Remove the incompatible PPA if you added it:

```bash
sudo add-apt-repository --remove ppa:xifan233/ppa
```

Add the signed Gitea archive:

```bash
sudo install -d -m 0755 /etc/apt/keyrings
curl -fsS --proto '=https' \
  https://git.pell.tw/api/packages/codex/debian/repository.key \
  -o /tmp/gitea-codex.asc
gpg --show-keys --with-fingerprint /tmp/gitea-codex.asc
sudo install -m 0644 /tmp/gitea-codex.asc /etc/apt/keyrings/gitea-codex.asc
echo 'deb [arch=amd64 signed-by=/etc/apt/keyrings/gitea-codex.asc] https://git.pell.tw/api/packages/codex/debian resolute main' \
  | sudo tee /etc/apt/sources.list.d/fcitx5-vinput-gitea.list
sudo apt update
apt-cache policy fcitx5-vinput
sudo apt install fcitx5-vinput
```

On **KDE Plasma / Wayland**, restart Fcitx through **System Settings → Keyboard →
Virtual Keyboard**: select **None → Apply**, then select **Fcitx 5 Wayland
Launcher** (or **Fcitx 5**) → **Apply**. If a manually started instance remains
after selecting None, run `fcitx5-remote --check -e` before selecting the launcher.
This re-establishes KWin's input-method connection without logging out.

Do not run `fcitx5 -r` or use the tray's Restart action on KDE Wayland: the new
process cannot reuse KWin's input-method socket, which can break Ctrl+Space and
Rime while Fcitx still appears to be running. On **X11**, `fcitx5 -r` is suitable.
See [Fcitx's KDE Wayland guidance](https://fcitx-im.org/wiki/Using_Fcitx_5_on_Wayland/en#KDE_Plasma).

Keep signature verification enabled. If an incompatible PPA package is already
installed and has a higher version, select the exact Gitea version shown by
`apt-cache policy` using `sudo apt install fcitx5-vinput=<version>`.

See [Gitea's Debian registry documentation](https://docs.gitea.com/usage/packages/debian/)
for registry and signing behavior.
