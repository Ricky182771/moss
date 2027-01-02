#!/usr/bin/env bash
# Prepara el codespace. La primera lista es la del paso "Instalar dependencias" del trabajo
# build de .github/workflows/ci.yml, y los de su paso "Keys en el llavero": si cambia allá, cambia aquí.
set -euo pipefail

sudo apt-get update
sudo apt-get install -y --no-install-recommends \
    cmake ninja-build g++ clang libcurl4-openssl-dev nlohmann-json3-dev catch2 \
    ripgrep bubblewrap \
    dbus gnome-keyring libglib2.0-bin libsecret-1-0 libsecret-tools

# Para tools/remote.sh (rsync) y la prueba a mano (tmux, python3).
sudo apt-get install -y --no-install-recommends rsync tmux python3
