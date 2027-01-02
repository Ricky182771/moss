#!/usr/bin/env bash
# Falla si en los archivos versionados (texto y nombres) reaparece lo que se
# quitó del proyecto: los addons, el bot y el contexto escolar.
set -euo pipefail
cd "$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"

removed='telegram|addon'
school='cecyte|servicio social|alumno|estudiante|escuela|escolar|plantel|bachiller'

# Dónde se puede nombrar lo quitado, y por qué. Nunca lo escolar.
allowed=(
    CHANGELOG.md                # lo que trajo cada versión publicada
    rpc/PROTOCOL.md             # qué cambió en la versión 2 del protocolo
    tests/test_config.cpp       # un config.json viejo sigue abriendo
    tests/test_code_command.cpp # los secretos viejos se siguen tapando
)
self=tools/check-repo.sh

# git grep sale con 1 si no halló nada y con más si falló: eso no es "limpio".
search() {
    local status=0
    git grep -nIiE "$@" || status=$?
    ((status <= 1)) || exit "$status"
}

found=$(
    search "$school" -- ":!$self"
    search "$removed" -- ":!$self" "${allowed[@]/#/:!}"
    git ls-files | grep -iE "$removed|$school" || true
)
if [[ -n $found ]]; then
    printf '%s\n' "$found" >&2
    echo "check-repo: lo de arriba ya no va en el repositorio (excepciones: $self)" >&2
    exit 1
fi
echo "check-repo: limpio"
