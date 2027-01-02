#!/usr/bin/env bash
# moss-rpc contra un llavero de verdad (gnome-keyring-daemon) en un bus de D-Bus y un HOME
# propios: nunca habla con el llavero de quien lo corre. Sin red ni keys de verdad.
#
# Uso: tools/check-keyring.sh <ruta a moss-rpc>
# Necesita dbus-run-session, gnome-keyring-daemon, secret-tool, gdbus, python3 y cc.
set -euo pipefail

fail() {
	echo "check-keyring.sh: $*" >&2
	exit 1
}

rpc=$(realpath "${1:?falta la ruta a moss-rpc}")

if [[ ${2:-} != --dentro ]]; then
	for program in dbus-run-session gnome-keyring-daemon secret-tool gdbus python3 cc; do
		command -v "$program" > /dev/null || fail "falta $program"
	done
	work=$(mktemp -d)
	trap 'rm -rf "$work"' EXIT
	mkdir -m 700 "$work/home" "$work/run"
	# env -i: ni el bus, ni la pantalla, ni las CHAT_* de quien lo corre.
	env -i PATH="$PATH" HOME="$work/home" XDG_RUNTIME_DIR="$work/run" LC_ALL=C.UTF-8 WORK="$work" \
		timeout 120 dbus-run-session -- bash "$0" "$rpc" --dentro
	exit
fi

[[ ${WORK:-} == /* && $HOME == "$WORK/home" ]] || fail "--dentro es solo para este script"
trap 'kill "${keyring_pid:-}" 2> /dev/null || true' EXIT
config=$HOME/.config/moss
credentials=$config/credentials.json
first=nvapi-ficticia-primera-0123456789
second=nvapi-ficticia-segunda-0123456789
endpoint=sk-ficticia-de-un-endpoint-0123456789

# Manda a un moss-rpc nuevo initialize y los mensajes dados ("método params"); sus respuestas
# quedan en $WORK/out, una por línea.
session() {
	local id=1 message
	{
		echo '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocol_version":2}}'
		for message in "$@"; do
			id=$((id + 1))
			echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"method\":\"${message%% *}\",\"params\":${message#* }}"
		done
	} | timeout 30 "$rpc" > "$WORK/out" 2> "$WORK/err" || fail "moss-rpc salió con $?"
	! grep -q '"error"' "$WORK/out" || fail "una respuesta con error: $(cat "$WORK/out")"
}
# expect <qué> <expresión de Python sobre r, el resultado de initialize>
expect() {
	python3 -I -c 'import json, sys
r = next(m["result"] for m in map(json.loads, open(sys.argv[1])) if m.get("id") == 1)
sys.exit(0 if eval(sys.argv[2]) else str(r))' "$WORK/out" "$2" || fail "$1"
	echo "bien: $1"
}
stored() { secret-tool lookup id "$(python3 -I -c 'import json, sys
print(json.load(open(sys.argv[1]))["id"])' "$credentials")"; }
no_plain_keys() {
	! grep -rlE "$first|$second|$endpoint" "$HOME" "$WORK/out" "$WORK/err" ||
		fail "hay una key en claro en los archivos de arriba"
	echo "bien: ninguna key en claro ($1)"
}
write_plain() {
	cat > "$credentials" <<-JSON
		{"version": 1, "keys": {"nvidia": "$first", "custom:lab": "$endpoint"}}
	JSON
	chmod 600 "$credentials" # No umask: un /tmp con ACL predeterminada la ignora.
}

mkdir -p -m 700 "$HOME/.config" "$config"
cat > "$config/config.json" << 'JSON'
{"provider": "nvidia", "model": "m1",
 "endpoints": [{"id": "lab", "name": "Lab", "base_url": "https://lab.example/v1"}]}
JSON
write_plain

# --- Sin libsecret, o con una a la que le faltan funciones: como siempre ---
mkdir "$WORK/rota" "$WORK/vacia"
echo "no es una biblioteca" > "$WORK/rota/libsecret-1.so.0"
echo | cc -shared -x c -o "$WORK/vacia/libsecret-1.so.0" -
for folder in rota vacia; do
	before=$(sha256sum "$credentials")
	LD_LIBRARY_PATH=$WORK/$folder session
	expect "sin libsecret ($folder) las keys del archivo sirven" 'r["ready"] and not r["warnings"]'
	[[ $(sha256sum "$credentials") == "$before" ]] || fail "sin libsecret cambió credentials.json"
done

# --- Con el llavero abierto ---
printf 'contraseña-de-prueba' | gnome-keyring-daemon --foreground --unlock --components=secrets \
	> "$WORK/keyring.log" 2>&1 &
keyring_pid=$!
for _ in $(seq 100); do
	if gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
		--method org.freedesktop.DBus.NameHasOwner org.freedesktop.secrets | grep -q true; then
		break
	fi
	kill -0 "$keyring_pid" || fail "gnome-keyring-daemon no arrancó: $(cat "$WORK/keyring.log")"
	sleep 0.1
done

session
expect "migra, con su aviso" 'r["ready"] and r["warnings"] == ["Tus API keys ahora están en el llavero del sistema."]'
no_plain_keys "después de migrar"
[[ $(stat -c %a "$credentials") == 600 ]] || fail "credentials.json no quedó en 0600"
session
expect "abre otra vez, sin repetir el aviso" 'r["ready"] and not r["warnings"]'
stored | grep -q "$endpoint" || fail "el elemento no trae la key del endpoint"

session "settings.provider.save {\"draft\":{\"provider\":\"nvidia\",\"base_url\":\"\",\"model\":\"m1\",\"api_key\":\"$second\"}}" \
	'settings.endpoint.delete {"id":"lab"}'
stored > "$WORK/secret"
grep -q "$second" "$WORK/secret" || fail "no se guardó la key nueva"
! grep -qE "$first|$endpoint" "$WORK/secret" || fail "siguen ahí la key vieja o la del endpoint"
rm "$WORK/secret"
no_plain_keys "después de cambiar una key y borrar un endpoint"
session
expect "la key nueva sirve" 'r["ready"]'

# --- Versión 2 sin llavero ---
LD_LIBRARY_PATH=$WORK/rota session
expect "versión 2 sin llavero: lo dice" 'not r["ready"] and "aquí no hay uno" in r["problem"] and "CHAT_API_KEY" in r["problem"]'

# --- Bloqueado y sin pantalla ---
gdbus call --session --dest org.freedesktop.secrets --object-path /org/freedesktop/secrets \
	--method org.freedesktop.Secret.Service.Lock "['/org/freedesktop/secrets/aliases/default']" > /dev/null
before=$(sha256sum "$credentials")
start=$SECONDS
session
((SECONDS - start < 5)) || fail "bloqueado y sin pantalla tardó $((SECONDS - start)) s"
expect "bloqueado y sin pantalla: lo dice enseguida" 'not r["ready"] and "está bloqueado" in r["problem"]'
CHAT_API_KEY=$first session
expect "con CHAT_API_KEY no hace falta abrirlo" 'r["ready"] and not r["warnings"]'
[[ $(sha256sum "$credentials") == "$before" ]] || fail "bloqueado, cambió credentials.json"

write_plain
session
expect "bloqueado, la versión 1 sigue y lo dice" 'r["ready"] and "siguen sin cifrar" in r["warnings"][0]'
grep -q "$first" "$credentials" || fail "se perdió la versión 1"
echo "Todo bien."
