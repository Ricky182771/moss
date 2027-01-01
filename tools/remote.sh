#!/usr/bin/env bash
# Compila y prueba Moss en un codespace de GitHub con lo que hay en el árbol de trabajo
# local (también sin commit). Nunca copia keys: .gitignore manda y no se reenvía el entorno.
#
#   tools/remote.sh up                    crea o despierta el codespace
#   tools/remote.sh check <preset>        sincroniza, configura, compila y prueba
#   tools/remote.sh build <preset>        sincroniza, configura y compila
#   tools/remote.sh test <preset> [regex] solo ctest, sobre lo ya compilado
#   tools/remote.sh run <comando>         sincroniza y corre un comando en la raíz remota
#   tools/remote.sh commits <base>        compila y prueba (dev) cada commit de base..HEAD
#   tools/remote.sh status | down         estado | detiene el codespace
#
# Presets: dev, asan, tsan, release y dev-off (sin Telegram ni Moss Code).
set -euo pipefail

REPO="${MOSS_REMOTE_REPO:-Ricky182771/moss}"
NAME="${MOSS_REMOTE_NAME:-moss-build}"
MACHINE="${MOSS_REMOTE_MACHINE:-standardLinux32gb}"
DIR="${MOSS_REMOTE_DIR:-/workspaces/moss}"
ROOT="$(git rev-parse --show-toplevel)"
HOST=moss-codespace
# Codespaces le pone a /tmp una ACL por defecto que gana a la umask de las pruebas.
# sync: con los binarios de asan a medio escribir, un fsync de las pruebas tardó hasta 23 s.
TEST_ENV="sync && export TMPDIR=/var/tmp"
STATE="${XDG_CACHE_HOME:-$HOME/.cache}/moss-remote"
mkdir -p "$STATE"
chmod 700 "$STATE"

die() { echo "remote.sh: $*" >&2; exit 2; }

codespace() {
    gh codespace list -R "$REPO" --json name,displayName \
        --jq "[.[] | select(.displayName == \"$NAME\") | .name][0] // empty"
}

connect() {
    CS="$(codespace)"
    [ -n "$CS" ] || die "no hay codespace \"$NAME\"; corre: tools/remote.sh up"
    # Despierta el codespace si estaba detenido.
    # El alias que da gh trae la rama ("cs.nombre.feat/x") y su "/" rompe rsync: se cambia.
    gh codespace ssh -c "$CS" --config | sed "s/^Host .*/Host $HOST/" > "$STATE/ssh_config"
    grep -q "^Host $HOST" "$STATE/ssh_config" \
        || die "gh no dio la configuración de ssh (¿falta sshd en el devcontainer?)"
    SSH=(ssh -F "$STATE/ssh_config" -o ControlMaster=auto
         -o "ControlPath=$STATE/%C" -o ControlPersist=120 -o ServerAliveInterval=30)
}

# 9>&-: la conexión que ssh deja abierta no se queda con el candado.
remote() { "${SSH[@]}" "$HOST" "cd $(printf %q "$DIR") && $1" < /dev/null 9>&-; }

sync_tree() {
    # Por contenido y sin conservar fechas: un archivo que cambió pero trae fecha vieja (otra rama,
    # otro árbol) no haría que Ninja recompilara.
    rsync -rlp --checksum --delete --exclude=/.git --exclude='/build*/' --filter=':- .gitignore' \
        -e "$(printf '%q ' "${SSH[@]}")" "$ROOT/" "$HOST:$DIR/" 9>&-
}

flags() {
    case "$1" in
        dev|asan|tsan|release) printf -- '--preset %s' "$1" ;;
        dev-off) printf -- '--preset dev -B build/dev-off -DCHATBOT_BUILD_TELEGRAM=OFF -DCHATBOT_BUILD_CODE=OFF' ;;
        *) die "preset desconocido: ${1:-(vacío)}" ;;
    esac
}

build() {
    local configure
    configure="$(flags "$1")"
    remote "cmake $configure > /dev/null && cmake --build build/$1 -j\$(nproc)"
}

run_tests() {
    local filter="" prepare=""
    flags "$1" > /dev/null
    [ -z "${2:-}" ] || filter="-R $(printf %q "$2")"
    # TSan falla al arrancar con vm.mmap_rnd_bits > 28, y en el contenedor no se puede bajar: sin
    # ASLR (setarch necesita el seccomp=unconfined de devcontainer.json).
    if [ "$1" = tsan ]; then
        prepare='run="setarch -R"; '
    fi
    remote "$TEST_ENV; run=; $prepare\$run ctest --test-dir build/$1 -j2 --output-on-failure $filter"
}

commits() {
    local base sha
    base="$(git rev-parse --verify "$1^{commit}")"
    remote "git fetch -q origin && git worktree prune"
    for sha in $(git rev-list --reverse "$base..HEAD"); do
        echo "== $(git log -1 --format='%h %s' "$sha")"
        # El commit tiene que estar en el remoto (push antes).
        # Fuera de /tmp y /var/tmp: un comando aislado los ve vacíos, y las pruebas de bwrap fallarían.
        remote "git worktree add -qf --detach /workspaces/moss-commits $sha 2>/dev/null \
                || git -C /workspaces/moss-commits checkout -q --detach $sha; \
                cd /workspaces/moss-commits && test \"\$(git rev-parse HEAD)\" = $sha \
                && cmake --preset dev > /dev/null && cmake --build --preset dev -j\$(nproc) \
                && $TEST_ENV && ctest --preset dev -j2" || die "no pasa: $sha"
    done
}

command="${1:-}"
[ $# -eq 0 ] || shift
case "$command" in
    up)
        if [ -z "$(codespace)" ]; then
            gh codespace create -R "$REPO" -b "${1:-$(git branch --show-current)}" -m "$MACHINE" \
                -d "$NAME" --idle-timeout 30m --retention-period 168h --default-permissions --status
        fi
        connect
        remote "nproc && cmake --version | head -1"
        ;;
    status) gh codespace list -R "$REPO" ;;
    down)
        CS="$(codespace)"
        [ -z "$CS" ] || gh codespace stop -c "$CS"
        ;;
    check|build|test|run|commits)
        [ $# -ge 1 ] || die "falta un argumento para $command"
        exec 9> "$STATE/lock"
        flock -n 9 || die "ya hay otra compilación remota en curso"
        connect
        case "$command" in
            check) flags "$1" > /dev/null; sync_tree; build "$1"; run_tests "$1" ;;
            build) flags "$1" > /dev/null; sync_tree; build "$1" ;;
            test) run_tests "$1" "${2:-}" ;;
            run) sync_tree; remote "$*" ;;
            commits) commits "$1" ;;
        esac
        ;;
    *) die "uso: up | check | build | test | run | commits | status | down" ;;
esac
