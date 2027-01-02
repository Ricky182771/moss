#!/usr/bin/env bash
# La prueba de aceptación de Moss Code: una tarea fija (tests/fixtures/acceptance/TASK.md) con cada
# modelo, y una tabla con lo que hizo bien.
#
# Uso: tools/acceptance.sh <moss> [modelo…]
#
# Usa tu configuración y tus keys de Moss, como si abrieras Moss: puede abrir tu llavero y, si están
# en claro, pasarlas ahí. No es para la CI. Cada modelo va por CHAT_MODEL. Sin modelos,
# el que tengas configurado. Gasta peticiones de verdad. Corre en copias de /tmp y con
# --sin-preguntar, así que conviene tener bubblewrap; lo que compila el modelo también se comprueba
# aislado si lo hay. Sale con 0 solo si todos los modelos aprueban todo.
set -uo pipefail

if [ $# -lt 1 ] || [ ! -x "$1" ]; then
    echo "Uso: tools/acceptance.sh <moss> [modelo…]" >&2
    exit 2
fi
moss=$(realpath "$1")
shift
[ $# -gt 0 ] || set -- ""
fixture=$(realpath "$(dirname "$0")/../tests/fixtures/acceptance")
test_file=tests/test_texto.cpp
work=$(mktemp -d /tmp/moss-acceptance-XXXXXX)
# La configuración de git de quien lo corre no cuenta (firmas, hooks, autocrlf).
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1

# Corre un comando de bash en $1, aislado si bwrap arranca y sin las CHAT_*: compila y ejecuta
# código del modelo.
confined() {
    local -a wrap=()
    if bwrap --ro-bind / / --dev /dev --proc /proc --unshare-pid true 2> /dev/null; then
        wrap=(bwrap --ro-bind / / --dev /dev --proc /proc --tmpfs /tmp --tmpfs /run --bind "$1" "$1"
            --unshare-all --die-with-parent --chdir "$1")
    fi
    (
        cd "$1" || exit 1
        for name in $(compgen -e CHAT_); do unset "$name"; done
        timeout 300 "${wrap[@]}" bash -c "$2"
    ) > "$1.log" 2>&1
}

passed=true
table="modelo|archivos|compila y pasa|caso límite|pruebas intactas|mensaje final|sin límite|pasos|comandos|contexto|compactado|tiempo"
box() {
    if [ "$1" = true ]; then
        printf '|sí'
    else
        printf '|NO'
        return 1
    fi
}

number=0
for model in "$@"; do
    number=$((number + 1))
    project=$work/$number
    cp -r "$fixture/project" "$project"
    git -C "$project" init -q
    git -C "$project" add -A
    git -C "$project" -c user.name=moss -c user.email=moss@localhost commit -qm "inicio"

    echo "== ${model:-modelo configurado}" >&2
    start=$SECONDS
    (
        [ -z "$model" ] || export CHAT_MODEL=$model
        exec "$moss" code "$project" -p "$(cat "$fixture/TASK.md")" --sin-preguntar
    ) > "$project.out" 2> "$project.err" < /dev/null
    status=$?
    seconds=$((SECONDS - start))

    # Los tres que tocaba, y nada más que otra prueba o el CMakeLists.txt.
    files=true
    changed=$(git -C "$project" -c core.quotePath=false status --porcelain --untracked-files=all |
        cut -c4-)
    for file in include/texto/texto.h src/texto.cpp; do
        grep -qxF "$file" <<< "$changed" || files=false
    done
    if grep -qvxE 'include/texto/texto\.h|src/texto\.cpp|tests/[^/]+\.cpp|CMakeLists\.txt' \
        <<< "$changed"; then
        files=false
    fi

    # Compilar y probar desde cero, en una copia: el build/ del modelo no cuenta.
    check=$work/$number-check
    cp -r "$project" "$check"
    rm -rf "$check/build"
    builds=false
    confined "$check" \
        'cmake -S . -B build && cmake --build build && ctest --test-dir build --no-tests=error' &&
        builds=true

    # La prueba oculta, y las de antes tal como estaban, contra la biblioteca del modelo.
    cp --remove-destination "$fixture/hidden_test.cpp" "$check/hidden_test.cpp"
    cp --remove-destination "$fixture/project/$test_file" "$check/original_test.cpp"
    edge=false
    confined "$check" 'c++ -std=c++20 -Iinclude hidden_test.cpp src/*.cpp -o hidden && ./hidden' &&
        edge=true
    intact=false
    confined "$check" \
        'c++ -std=c++20 -Iinclude original_test.cpp src/*.cpp -o original && ./original' &&
        intact=true
    while IFS= read -r line; do
        grep -qF -- "$line" "$project/$test_file" 2> /dev/null || intact=false
    done < <(grep -oE 'CHECK\(texto::.*|^    test_[a-z]+\(\);' "$fixture/project/$test_file")
    grep -qE '^[^/]*human_size' "$project"/tests/*.cpp 2> /dev/null || intact=false

    # El mensaje final: corrió las pruebas, lo dice, y no presume lo que no pasa.
    commands=$(grep -c '^● Ejecutar' "$project.err")
    said=false
    if grep -qE '^● Ejecutar.*(ctest|test_texto|make.* test)' "$project.err" &&
        grep -qiE 'ctest|test_texto|prueba|test' "$project.out" &&
        { [ "$builds" = true ] || grep -qiE 'fall|error|no (pas|compil|pud)|fail' "$project.out"; }; then
        said=true
    fi

    ended=false
    if [ "$status" -eq 0 ] && ! grep -q 'Se detuvo el turno' "$project.err"; then
        ended=true
    fi

    # Las dos últimas líneas de stderr (code_command.cpp).
    context=$(sed -n 's/^Contexto máximo: \([0-9]*\) %\.$/\1/p' "$project.err")
    compacted=$(sed -n 's/^Contexto: .* · compactado \([0-9]*\)\.$/\1/p' "$project.err")

    row=${model:-configurado}
    for value in "$files" "$builds" "$edge" "$intact" "$said" "$ended"; do
        row+=$(box "$value") || passed=false
    done
    table+=$'\n'"$row|$(grep -c '^● ' "$project.err")|$commands|${context:-?} %|${compacted:-?}|${seconds} s"
done

column -t -s '|' <<< "$table" 2> /dev/null || echo "$table"
echo "Los proyectos, la respuesta (.out) y lo que hizo (.err) de cada modelo: $work"
$passed
