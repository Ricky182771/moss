#!/usr/bin/env python3
"""La prueba de punta a punta de `moss code -p`, sin red ni keys.

Uso: python3 -I tools/check-code-e2e.py <ruta a moss>     (en Windows: python -I ... moss.exe)

Por cada guion de tests/data/fake-llm/code-*.json arranca tools/fake-llm.py en un
puerto libre de 127.0.0.1 (con --require-reasoning-replay y --log-requests) y corre
`moss code <copia temporal de tests/data/code-project> -p ...` con un entorno aislado: sin las CHAT_* de
quien lo corre, con la configuracion de Moss en una carpeta temporal (una copia de moss
con moss.portable, igual en Linux y en Windows, donde la carpeta de AppData no sale del
entorno) y sin proxy. Comprueba el codigo de salida, stdout (solo la respuesta final),
las lineas de stderr, las peticiones que recibio el servidor y los archivos de la copia,
byte por byte: solo cambia lo que dice el caso. No depende de git ni de rg.
En Linux, ademas: los comandos (los que necesitan aislamiento se saltan si bwrap no arranca,
salvo con CHATBOT_REQUIRE_BWRAP=1) y tools/acceptance.sh con un guion que aprueba y dos que no.
Solo biblioteca estandar.
"""
import json
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PROJECT = REPO / "tests" / "data" / "code-project"
SCRIPTS = REPO / "tests" / "data" / "fake-llm"
KEY = "ci-sin-key-real"
MARK = "● "  # La marca de cada herramienta en stderr.
WINDOWS = os.name == "nt"
LINUX = sys.platform == "linux"  # Donde hay comandos.
LIMIT = 120  # Segundos para que moss termine.

READ_TOOLS = ["glob", "grep", "read", "todo_write"]
TOOLS = sorted(READ_TOOLS + ["edit", "write"] + (["bash"] if LINUX else []))
# Archivos de unos 12 KB: en una ventana de 16 000 tokens (56 000 bytes) no caben cinco.
BIG = {"grande%d.txt" % n: ("archivo %d %s\n" % (n, "x" * 90) * 120).encode() for n in range(1, 6)}
EDITED = (PROJECT / "src" / "util.cpp").read_bytes().replace(b"GRILLO-4410", b"GRILLO-5521")

CASES = [
    {
        "script": "code-tres-pasos.json",
        "prompt": "Que dice el README",
        "exit": 0,
        "stdout": "Listo: el README.md trae la clave ZORZAL-7731.\n",
        "stderr_has": [MARK + "Buscar archivos *.md", MARK + "Leer README.md"],
        "requests": 3,
        "tool_has": ["README.md", "ZORZAL-7731"],  # El resultado de glob y el de read, en orden.
    },
    {
        "script": "code-grep.json",
        "prompt": "Donde esta la marca",
        "exit": 0,
        "stdout": "La marca GRILLO-4410 está en src/util.cpp.\n",
        "stderr_has": [MARK + 'Buscar "GRILLO-[0-9]+"'],
        "requests": 2,
        "tool_has": ["GRILLO-4410"],
    },
    {
        "script": "code-limite.json",
        "prompt": "Explora todo",
        "config": {"code": {"max_steps": 2}},
        "exit": 1,
        "stdout": "",
        "stderr_has": [MARK + "Buscar archivos *.md", MARK + "Leer README.md",
                       "Se detuvo el turno: llegó al límite de 2 peticiones"],
        "stderr_not": [MARK + "Buscar \"GRILLO"],
        "requests": 2,
        "tool_has": ["README.md"],  # El de read no se manda: el limite corta antes de la 3a peticion.
    },
    {
        "script": "code-editar.json",
        "prompt": "Cambia la marca",
        "args": ["--sin-preguntar"],
        "exit": 0,
        "stdout": "Cambié la marca.\n",
        "stderr_has": [MARK + "Leer src/util.cpp", MARK + "Editar src/util.cpp (+1 −1)"],
        "stderr_not": ["[error]"],
        "requests": 3,
        "tool_has": ["GRILLO-4410", "Edited src/util.cpp"],
        "files": {"src/util.cpp": EDITED},
    },
    {
        "script": "code-crear.json",
        "prompt": "Crea las notas",
        "args": ["--modo", "aceptar"],
        "exit": 0,
        "stdout": "Creé las notas.\n",
        "stderr_has": [MARK + "Escribir docs/notas/nueva.md (+3)"],
        "requests": 2,
        "tool_has": ["Created docs/notas/nueva.md"],
        "files": {"docs/notas/nueva.md": "# Notas\n\nÑandú.\n".encode()},
    },
    {  # Lo mismo sin permiso: se rechaza y el modelo recibe el motivo.
        "script": "code-editar.json",
        "prompt": "Cambia la marca",
        "exit": 0,
        "stdout": "Cambié la marca.\n",  # Lo dice el guion, que no lee el rechazo.
        "stderr_has": [MARK + "Editar src/util.cpp\n", "[error] Necesita aprobación"],
        "requests": 3,
        "tool_has": ["GRILLO-4410", "needs the user's approval"],
    },
    {
        "script": "code-editar-sin-leer.json",
        "prompt": "Cambia la marca",
        "args": ["--sin-preguntar"],
        "exit": 0,
        "stdout": "Ya quedó.\n",
        "stderr_has": ["[error] Falta leerlo primero", MARK + "Editar src/util.cpp (+1 −1)"],
        "requests": 4,
        "tool_has": ["Read the file first", "GRILLO-4410", "Edited src/util.cpp"],
        "files": {"src/util.cpp": EDITED},
    },
    {
        "script": "code-protegido.json",
        "prompt": "Escribe donde no se puede",
        "args": ["--sin-preguntar"],
        "project": {".git/config": b"[core]\n"},
        "exit": 0,
        "stdout": "No pude.\n",
        "stderr_has": ["[error]"],
        "requests": 2,
        "tool_has": ["Path is protected", "Path is protected", "Path is outside the project"],
    },
    {
        "script": "code-editar.json",
        "prompt": "Cambia la marca",
        "args": ["--modo", "plan"],
        "exit": 0,
        "stdout": "Cambié la marca.\n",
        "stderr_has": ["[error] En modo Plan no se cambia nada"],
        "requests": 3,
        "tools": READ_TOOLS,
        "tool_has": ["GRILLO-4410", "Plan mode is on"],
    },
    {  # Las reglas que permiten, sin aceptar, se ignoran.
        "script": "code-editar.json",
        "prompt": "Cambia la marca",
        "project": {".moss/settings.json": b'{"permissions": {"allow": ["edit"]}}\n'},
        "exit": 0,
        "stdout": "Cambié la marca.\n",
        "stderr_has": ["Aviso: las reglas allow de .moss/ se ignoran", "[error] Necesita aprobación"],
        "requests": 3,
        "tool_has": ["GRILLO-4410", "needs the user's approval"],
    },
    {  # Un turno que no cabe: el servidor lo rechaza, se compacta y sigue.
        "script": "code-ventana.json",
        "prompt": "Lee todo",
        "project": BIG,
        "server": ["--usage", "final", "--max-context-bytes", "56000"],
        "exit": 0,
        "stdout": "Leí los cinco.\n",
        "stderr_has": ["Contexto compactado: 1", "· 8 peticiones · podado 0 · compactado 1.\n"],
        "requests": 8,
        "tool_has": ["archivo 5"],
        "last_has": ["RESUMEN: leí cuatro archivos.", "verbatim:\n\nLee todo\n"],
    },
    {  # Con la ventana configurada basta con podar, y el servidor nunca rechaza nada.
        "script": "code-podar.json",
        "prompt": "Lee todo",
        "project": BIG,
        "config": {"provider": "nvidia", "models": {"nvidia": {"fake": {"context_window": 16000}}}},
        "server": ["--usage", "text", "--max-context-bytes", "56000", "--reject-stream-options"],
        "exit": 0,
        "stdout": "Leí los cuatro.\n",
        "stderr_has": ["del contexto.", "· compactado 0.\n"],
        "requests": 6,  # La primera se repite sin stream_options.
        "tool_has": ["[Old tool output removed"] * 3 + ["archivo 4"],
    },
]

COMMAND_CASES = [
    {  # Edita, compila, falla, corrige y vuelve a compilar.
        "script": "code-compilar.json",
        "prompt": "Cambia el calculo",
        "args": ["--sin-preguntar"],
        "bwrap": True,
        "exit": 0,
        "stdout": "Cambié el cálculo; compila y corre.\n",
        "stderr_has": [MARK + "Ejecutar g++ -std=c++20", "[error] Salió con 1 · "],
        "stderr_not": ["sin aislar"],
        "requests": 6,
        "tool_has": ["doble", "Edited src/util.cpp", "Exit code: 1", "Edited src/util.cpp",
                     "hola desde main\nExit code: 0"],
        "files": {"src/util.cpp": (PROJECT / "src" / "util.cpp").read_bytes().replace(
            b"x * 2;", b"2 * x;")},
    },
    {  # Nadie lo puede aprobar: se rechaza y el modelo recibe el motivo.
        "script": "code-comando.json",
        "prompt": "Corre algo",
        "args": ["--modo", "aceptar"],
        "exit": 0,
        "stdout": "No pude.\n",
        "stderr_has": [MARK + "Ejecutar echo hola", "[error]"],
        "requests": 2,
        "tool_has": ["needs the user's approval"],
    },
    {  # Una regla que permite, sin aceptar.
        "script": "code-comando.json",
        "prompt": "Corre algo",
        "project": {".moss/settings.json": b'{"permissions": {"allow": ["bash"]}}\n'},
        "exit": 0,
        "stdout": "No pude.\n",
        "stderr_has": ["Aviso: las reglas allow de .moss/ se ignoran", "[error]"],
        "requests": 2,
        "tool_has": ["needs the user's approval"],
    },
    {  # Lo que siempre pregunta, tambien con --sin-preguntar.
        "script": "code-siempre-pregunta.json",
        "prompt": "Borra todo",
        "args": ["--sin-preguntar"],
        "exit": 0,
        "stdout": "No pude.\n",
        "stderr_has": ["[error]"],
        "requests": 2,
        "tool_has": ["the user's approval"] * 3,
    },
    {  # Aislado: ni .git, ni .moss, ni fuera del proyecto, ni las CHAT_*.
        "script": "code-aislado.json",
        "prompt": "Sal de aqui",
        "args": ["--sin-preguntar"],
        "bwrap": True,
        "project": {".git/config": b"[core]\n", ".moss/settings.json": b"{}\n"},
        "exit": 0,
        "stdout": "No pude.\n",
        "stderr_has": ["[error]"],
        "requests": 2,
        "tool_has": ["Read-only file system", "Read-only file system", "listo", "MOSS_CODE=1"],
        "tool_not": ["CHAT_"],
    },
]

# tools/acceptance.sh con cada guion: la fila que sale en la tabla.
ACCEPTANCE = [
    ("acceptance-bien.json", "sí sí sí sí sí sí"),
    ("acceptance-sin-compilar.json", "sí sí sí sí NO sí"),
    ("acceptance-borra-prueba.json", "sí sí sí NO sí sí"),
]


def bwrap_works():
    try:
        done = subprocess.run(["bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
                               "--unshare-pid", "true"], stdin=subprocess.DEVNULL, capture_output=True)
        works, why = done.returncode == 0, text_of(done.stderr)
    except OSError as e:
        works, why = False, str(e)
    if not works and os.environ.get("CHATBOT_REQUIRE_BWRAP") == "1":
        raise Fail("bwrap no arranca: %s" % why)
    return works


class Fail(Exception):
    pass


def isolated_env(work, port):
    """Un entorno minimo: lo que necesitan python y moss para arrancar, y nada mas."""
    keep = {"PATH", "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "COMSPEC", "PATHEXT"}
    env = {k: v for k, v in os.environ.items() if k.upper() in keep}
    tmp = work / "tmp"
    tmp.mkdir()
    home = work / "home"
    home.mkdir()
    env.update(TEMP=str(tmp), TMP=str(tmp), TMPDIR=str(tmp), HOME=str(home),
               USERPROFILE=str(home), APPDATA=str(home / "AppData" / "Roaming"),
               LOCALAPPDATA=str(home / "AppData" / "Local"),
               XDG_CONFIG_HOME=str(work / "xdg-config"), XDG_DATA_HOME=str(work / "xdg-data"),
               XDG_STATE_HOME=str(work / "xdg-state"), XDG_CACHE_HOME=str(work / "xdg-cache"),
               NO_PROXY="127.0.0.1,localhost", no_proxy="127.0.0.1,localhost")
    if not WINDOWS:
        env["LC_ALL"] = "C.UTF-8"
    env.update(CHAT_BASE_URL="http://127.0.0.1:%d/v1" % port, CHAT_API_KEY=KEY,
               CHAT_MODEL="fake", CHAT_DATA_DIR=str(work / "chats"), CHAT_KEY_STORE="file")
    return env


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_server(server, port, server_err):
    end = time.monotonic() + 30
    while time.monotonic() < end:
        if server.poll() is not None:
            raise Fail("fake-llm.py no arranco (salio con %s): %s"
                       % (server.returncode, server_err.read_text(encoding="utf-8", errors="replace")))
        try:
            socket.create_connection(("127.0.0.1", port), 0.5).close()
            return
        except OSError:
            time.sleep(0.1)
    raise Fail("fake-llm.py no escucha en el puerto %d tras 30 s" % port)


def stop(server):
    if server.poll() is None:
        server.terminate()
        try:
            server.wait(5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()


def text_of(data):
    return data.decode("utf-8", errors="replace").replace("\r\n", "\n")


def files_in(folder):
    return {p.relative_to(folder).as_posix(): p.read_bytes() for p in folder.rglob("*") if p.is_file()}


def check_log(case, log):
    lines = log.read_text(encoding="utf-8").splitlines() if log.exists() else []
    for i, line in enumerate(lines):
        for what in ("authorization", KEY):
            if what in line.lower():
                raise Fail("peticion %d: el registro contiene %r" % (i, what))
    reqs = [json.loads(line) for line in lines]
    if len(reqs) != case["requests"]:
        raise Fail("el servidor recibio %d peticiones, se esperaban %d" % (len(reqs), case["requests"]))
    names = sorted(t.get("function", {}).get("name") for t in reqs[0].get("tools") or [])
    if names != case.get("tools", TOOLS):
        raise Fail("la primera peticion trae las herramientas %s" % names)
    system = [m for m in reqs[0]["messages"] if m.get("role") == "system"]
    if len(system) != 1 or "AGENTS.md" not in system[0]["content"] \
            or "frases cortas" not in system[0]["content"]:
        raise Fail("el mensaje system no trae el AGENTS.md del proyecto de prueba")
    # Todas las peticiones traen lo mismo; la ultima, el historial completo del turno.
    for i, r in enumerate(reqs):
        for m in r["messages"]:
            if m.get("role") == "assistant" and m.get("tool_calls") and not m.get("reasoning_content"):
                raise Fail("peticion %d: un asistente con tool_calls sin reasoning_content" % i)
    for want in case.get("last_has", []):
        if not any(want in (m.get("content") or "") for m in reqs[-1]["messages"]):
            raise Fail("la ultima peticion no trae %r" % want)
    tool = [m for m in reqs[-1]["messages"] if m.get("role") == "tool"]
    if len(tool) != len(case["tool_has"]):
        raise Fail("la ultima peticion trae %d mensajes tool, se esperaban %d"
                   % (len(tool), len(case["tool_has"])))
    for m, expected in zip(tool, case["tool_has"]):
        if expected not in m.get("content", ""):
            raise Fail("un mensaje tool no trae %r: %r" % (expected, m.get("content")))
        for unwanted in case.get("tool_not", []):
            if unwanted in m.get("content", ""):
                raise Fail("un mensaje tool trae %r: %r" % (unwanted, m.get("content")))


def start_server(work, env, port, script, log, extra=()):
    server_err = work / "fake-llm.err"
    with open(server_err, "wb") as err:
        server = subprocess.Popen(
            [sys.executable, "-I", str(REPO / "tools" / "fake-llm.py"), "--port", str(port),
             "--script", str(SCRIPTS / script), "--log-requests", str(log),
             "--require-reasoning-replay", *extra],
            env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err)
    try:
        wait_for_server(server, port, server_err)
    except Fail:
        stop(server)
        raise
    return server


def portable_copy(moss, work):
    """Una copia de moss en modo portable: la configuracion sale de datos/ junto a ella."""
    bin_dir = work / "bin"
    (bin_dir / "datos").mkdir(parents=True)
    shutil.copy2(moss, bin_dir)
    (bin_dir / "moss.portable").touch()
    return bin_dir


def run_acceptance(moss, script, row):
    work = Path(tempfile.mkdtemp(prefix="moss-acceptance-e2e-"))
    server = None
    try:
        port = free_port()
        env = isolated_env(work, port)
        bin_dir = portable_copy(moss, work)
        server = start_server(work, env, port, script, work / "peticiones.jsonl")
        done = subprocess.run([str(REPO / "tools" / "acceptance.sh"), str(bin_dir / moss.name), "fake"],
                              env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=600)
        out = text_of(done.stdout)
        lines = [" ".join(line.split()) for line in out.splitlines()]
        # Al final: contexto maximo, compactaciones y tiempo.
        if not any(line.startswith("fake " + row + " ") and re.search(r" \d+ % 0 \d+ s$", line)
                   for line in lines) \
                or done.returncode != (1 if "NO" in row else 0):
            kept = Path(out.rsplit(": ", 1)[-1].strip())
            logs = "".join("\n--- %s\n%s" % (p.name, text_of(p.read_bytes())[-3000:])
                           for p in sorted(kept.glob("1*.*")) if p.is_file())
            raise Fail("acceptance.sh salio con %d, se esperaba %r:\n%s%s%s"
                       % (done.returncode, row, out, text_of(done.stderr), logs))
        shutil.rmtree(out.rsplit(": ", 1)[-1].strip(), ignore_errors=True)
    finally:
        if server is not None:
            stop(server)
        shutil.rmtree(work, ignore_errors=True)


def alive_in(folder):
    """Los procesos cuya carpeta es folder: {pid: linea de comandos}."""
    found = {}
    for proc in Path("/proc").glob("[0-9]*"):
        try:
            if os.readlink(proc / "cwd") == str(folder):
                found[int(proc.name)] = text_of((proc / "cmdline").read_bytes()).replace("\0", " ")
        except OSError:
            pass
    return found


def drain(master, seconds):
    """Lee lo que moss dibuja, como lo haria la terminal: si nadie lo lee, se queda escribiendo."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if select.select([master], [], [], 0.05)[0]:
            os.read(master, 65536)


def run_closed(moss, screen):
    """Moss termina (SIGTERM, o se cierra la terminal) con un comando sin aislar corriendo, que
    ademas ignora las senales: no queda vivo."""
    import fcntl
    import pty
    import termios
    work = Path(tempfile.mkdtemp(prefix="moss-code-e2e-"))
    server = child = master = None
    try:
        port = free_port()
        env = isolated_env(work, port)
        bin_dir = portable_copy(moss, work)
        (bin_dir / "datos" / "config.json").write_text('{"code": {"sandbox": {"mode": "off"}}}')
        project = work / "proyecto"
        shutil.copytree(PROJECT, project)
        (project / "terco.sh").write_text(
            "trap '' HUP TERM\ntouch listo\nwhile :; do sleep 0.1; done\n")
        server = start_server(work, env, port, "code-largo.json", work / "peticiones.jsonl")
        argv = [str(bin_dir / moss.name), "code", str(project), "--sin-preguntar"]
        if screen:
            pid, master = pty.fork()
            if pid == 0:
                os.execve(argv[0], argv, {**env, "TERM": "xterm-256color"})
            child = pid
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
            drain(master, 2)
            os.write(master, b"corre")
            drain(master, 1)
            os.write(master, b"\r")
        else:
            process = subprocess.Popen(argv + ["-p", "corre"], env=env, stdin=subprocess.DEVNULL,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            child = process.pid
        end = time.monotonic() + LIMIT
        while not (project / "listo").exists():
            if time.monotonic() > end:
                raise Fail("el comando no arranco")
            if screen:
                drain(master, 0.05)
            else:
                time.sleep(0.05)
        if screen:
            os.close(master)
            master = None
        else:
            os.kill(child, signal.SIGTERM)
        end = time.monotonic() + 10
        while os.waitpid(child, os.WNOHANG)[0] == 0:
            if time.monotonic() > end:
                raise Fail("moss no termino")
            time.sleep(0.05)
        child = None
        left = alive_in(project)
        if left:
            raise Fail("quedaron vivos: %s" % list(left.values()))
    finally:
        if child is not None:
            os.kill(child, signal.SIGKILL)
        if master is not None:
            os.close(master)
        if server is not None:
            stop(server)
        for pid in alive_in(work / "proyecto"):
            os.kill(pid, signal.SIGKILL)
        shutil.rmtree(work, ignore_errors=True)


def run_case(moss, case):
    work = Path(tempfile.mkdtemp(prefix="moss-code-e2e-"))
    server = None
    try:
        port = free_port()
        env = isolated_env(work, port)
        bin_dir = portable_copy(moss, work)
        if "config" in case:
            (bin_dir / "datos" / "config.json").write_text(json.dumps(case["config"]), encoding="utf-8")
        project = work / "proyecto"
        shutil.copytree(PROJECT, project)
        for name, data in case.get("project", {}).items():
            (project / name).parent.mkdir(parents=True, exist_ok=True)
            (project / name).write_bytes(data)
        expected = {**files_in(project), **case.get("files", {})}
        log = work / "peticiones.jsonl"
        server = start_server(work, env, port, case["script"], log, case.get("server", ()))
        try:
            done = subprocess.run([str(bin_dir / Path(moss).name), "code", str(project), "-p", case["prompt"]]
                                  + case.get("args", []), env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=LIMIT)
        except subprocess.TimeoutExpired:
            raise Fail("moss no termino en %d s" % LIMIT)
        out, err = text_of(done.stdout), text_of(done.stderr)
        if done.returncode != case["exit"]:
            raise Fail("moss salio con %d, se esperaba %d. stderr:\n%s" % (done.returncode, case["exit"], err))
        if out != case["stdout"]:
            raise Fail("stdout es %r, se esperaba %r" % (out, case["stdout"]))
        for want in case["stderr_has"]:
            if want not in err:
                raise Fail("stderr no trae %r. stderr:\n%s" % (want, err))
        for unwanted in case.get("stderr_not", []):
            if unwanted in err:
                raise Fail("stderr no deberia traer %r. stderr:\n%s" % (unwanted, err))
        check_log(case, log)
        found = files_in(project)
        changed = sorted(n for n in expected.keys() | found.keys() if expected.get(n) != found.get(n))
        if changed or (work / "fuera.txt").exists() or (work / "home" / "fuera.txt").exists():
            raise Fail("los archivos no quedaron como se esperaba: %s" % (changed or "../fuera.txt"))
    finally:
        if server is not None:
            stop(server)
        shutil.rmtree(work, ignore_errors=True)


def main():
    if len(sys.argv) != 2:
        sys.exit("Uso: python3 -I tools/check-code-e2e.py <ruta a moss>")
    moss = Path(sys.argv[1])
    if not moss.is_file():
        print("FALLO: no existe %s" % moss)
        return 1
    moss = moss.resolve()
    original = files_in(PROJECT)
    try:
        isolated = LINUX and bwrap_works()
        for case in CASES + (COMMAND_CASES if LINUX else []):
            print("== guion: %s %s" % (case["script"], " ".join(case.get("args", []))), flush=True)
            if case.get("bwrap") and not isolated:
                print("   SALTADO: bwrap no arranca aqui")
                continue
            run_case(moss, case)
        for screen in (False, True) if LINUX else ():
            print("== se cierra %s con un comando corriendo" % ("la terminal" if screen else "moss -p"),
                  flush=True)
            run_closed(moss, screen)
        for script, row in ACCEPTANCE if LINUX else []:
            print("== aceptacion: %s" % script, flush=True)
            run_acceptance(moss, script, row)
    except Fail as e:
        print("FALLO: %s" % e)
        return 1
    if files_in(PROJECT) != original:
        print("FALLO: cambio %s, que solo se copia" % PROJECT)
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
