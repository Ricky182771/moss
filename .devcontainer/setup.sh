#!/usr/bin/env bash
# Prepara el codespace. La primera lista es la del paso "Instalar dependencias" del trabajo
# build de .github/workflows/ci.yml: si cambia allá, cambia aquí.
set -euo pipefail

sudo apt-get update
sudo apt-get install -y --no-install-recommends \
    cmake ninja-build g++ clang libcurl4-openssl-dev nlohmann-json3-dev catch2 tzdata \
    ripgrep bubblewrap

# Para tools/remote.sh (rsync) y la prueba a mano (tmux, python3).
sudo apt-get install -y --no-install-recommends rsync tmux python3
