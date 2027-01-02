#!/usr/bin/env python3
"""Se va la luz: moss code muere con SIGKILL en cada punto de un turno y despues se reanuda.

Uso: python3 -I tools/check-code-kill.py <ruta a moss>     (solo Linux)

Cada caso corre `moss code <copia de tests/data/code-project> --continuar -p ...` contra
tools/fake-llm.py, lo mata en el punto que dice y lo vuelve a correr. En todos: el archivo de la
sesion es JSON valido, lo que ya se habia visto sigue ahi, la sesion abre, el modelo recibe un
historial valido, nada se corre dos veces y no queda ningun .tmp. Entorno aislado, sin red ni keys.
Solo biblioteca estandar.
"""
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

spec = importlib.util.spec_from_file_location("e2e", Path(__file__).with_name("check-code-e2e.py"))
e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(e2e)
Fail = e2e.Fail

INTERRUPTED = "Moss was closed before this finished."
RESUMED = "[This session was resumed after "


def bash(command):
    return {"name": "bash", "arguments": {"command": command, "description": "prueba"}}


def step(*calls, **keys):
    return {"reasoning": "pienso", "tool_calls": list(calls), **keys}


READ = {"name": "read", "arguments": {"path": "src/util.cpp"}}
EDIT = {"name": "edit", "arguments": {"path": "src/util.cpp", "old_string": "GRILLO-4410",
                                      "new_string": "GRILLO-5521"}}
# Cada comando deja una linea en `corridas`: al reanudar no puede haber mas.
SLOW = bash("echo lento >> corridas; echo parcial; sleep 60")

# when: cuando matarlo; seen: lo que la sesion ya tiene que traer; interrupted: si quedo una llamada
# sin resultado; unsent: el mensaje que regresa.
CASES = [
    {"name": "esperando la primera respuesta", "script": [{"content": "tarde", "wait": 60}],
     "when": ("requests", 1), "nothing": True},
    {"name": "esperando la respuesta del segundo turno", "first": [{"content": "Hola."}],
     "script": [{"content": "tarde", "wait": 60}], "when": ("requests", 1),
     "seen": ["primer turno", "Hola."], "unsent": True},
    {"name": "con las llamadas recibidas", "script": [step(SLOW, READ)],
     "when": ("saved", "echo lento"), "seen": ["echo lento"], "interrupted": True},
    {"name": "a medio comando", "script": [step(READ), step(SLOW)], "when": ("file", "corridas"),
     "seen": ["GRILLO-4410", "echo lento"], "interrupted": True},
    {"name": "entre dos resultados", "script": [step(bash("echo uno >> corridas; echo primero"), SLOW)],
     "when": ("lines", 2), "seen": ["primero", "echo lento"], "interrupted": True},
    {"name": "despues de editar", "script": [step(READ), step(EDIT), {"content": "tarde", "wait": 60}],
     "when": ("requests", 3), "seen": ["Edited src/util.cpp"]},
    # Dos salidas de 15 KB no caben en 40 000 bytes: la tercera peticion se rechaza y la cuarta es la
    # del resumen, que no llega.
    {"name": "compactando", "server": ["--max-context-bytes", "40000"],
     "script": [step(bash("echo uno >> corridas; seq 3000")),
                step(bash("echo dos >> corridas; seq 4000 7000")),
                {"content": "tarde", "wait": 60}],
     "when": ("requests", 4), "seen": ["2999", "6999"]},
]
# Y donde caiga: un turno con de todo, cortado en momentos repartidos.
ANYWHERE = [step(READ), step(EDIT, bash("echo uno >> corridas; sleep 0.2"), READ),
            step(bash("echo dos >> corridas")), {"content": "Listo. " * 20}]


def check_history(messages):
    """Lo que exigen los proveedores: cada llamada con su resultado, y nunca dos User seguidos."""
    if messages[0]["role"] != "system" or messages[1]["role"] != "user":
        raise Fail("la peticion no empieza con system y user")
    waiting = []
    before = "system"
    for m in messages[1:]:
        if m["role"] == "tool":
            if not waiting or m["tool_call_id"] != waiting.pop(0):
                raise Fail("un resultado sin su llamada: %r" % m)
        else:
            if waiting:
                raise Fail("quedaron llamadas sin resultado: %s" % waiting)
            if m["role"] == "user" and before == "user":
                raise Fail("dos mensajes user seguidos")
            waiting = [c["id"] for c in m.get("tool_calls") or []]
        before = m["role"]
    if waiting:
        raise Fail("quedaron llamadas sin resultado: %s" % waiting)


def requests_in(log):
    return [json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()] \
        if log.exists() else []


class World:
    def __init__(self, moss):
        self.work = Path(tempfile.mkdtemp(prefix="moss-kill-"))
        self.env = e2e.isolated_env(self.work, 1)
        self.moss = e2e.portable_copy(moss, self.work) / moss.name
        self.project = self.work / "proyecto"
        self.sessions = self.work / "chats" / "code" / "sessions"
        shutil.copytree(e2e.PROJECT, self.project)
        self.runs = 0

    def config(self, **code):
        (self.moss.parent / "datos" / "config.json").write_text(
            json.dumps({"code": {"sandbox": {"mode": "off"}, **code}}))

    def start(self, script, prompt, extra=()):
        """Arranca el servidor con script y moss con prompt; regresa (servidor, moss, registro)."""
        self.runs += 1
        path = self.work / ("guion%d.json" % self.runs)
        path.write_text(json.dumps(script))
        log = self.work / ("peticiones%d.jsonl" % self.runs)
        port = e2e.free_port()
        self.env["CHAT_BASE_URL"] = "http://127.0.0.1:%d/v1" % port
        server = e2e.start_server(self.work, self.env, port, path, log, extra)
        process = subprocess.Popen(
            [str(self.moss), "code", str(self.project), "--continuar", "--sin-preguntar", "-p", prompt],
            env=self.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return server, process, log

    def finish(self, script, prompt, extra=()):
        server, process, log = self.start(script, prompt, extra)
        try:
            out, err = process.communicate(timeout=e2e.LIMIT)
        finally:
            if process.poll() is None:
                process.kill()
            e2e.stop(server)
        if process.returncode != 0:
            raise Fail("moss salio con %d:\n%s" % (process.returncode, e2e.text_of(err)))
        return e2e.text_of(out), e2e.text_of(err), requests_in(log)

    def files(self):
        return sorted(self.sessions.glob("*.json")) if self.sessions.is_dir() else []

    def ran(self):
        path = self.project / "corridas"
        return path.read_text().splitlines() if path.exists() else []

    def reached(self, when, log):
        kind, what = when
        if kind == "requests":
            return len(requests_in(log)) >= what
        if kind == "saved":
            return any(what in p.read_text(encoding="utf-8") for p in self.files())
        if kind == "file":
            return (self.project / what).exists()
        return len(self.ran()) >= what

    def kill(self, script, when, extra=()):
        """Corre script y lo mata; when: el punto, o los segundos desde que arranca."""
        server, process, log = self.start(script, "el que se corta", extra)
        try:
            if isinstance(when, tuple):
                end = time.monotonic() + e2e.LIMIT
                while not self.reached(when, log):
                    if process.poll() is not None or time.monotonic() > end:
                        raise Fail("no llego a %s:\n%s" % (when, e2e.text_of(process.stderr.read())))
                    time.sleep(0.002)
                if when[0] != "saved":
                    time.sleep(0.5)  # Lo que ya se vio alcanza a guardarse; "saved" corta en seco.
            else:
                time.sleep(when)
        finally:
            process.send_signal(signal.SIGKILL)
            process.wait()
            e2e.stop(server)
            for pid in e2e.alive_in(self.project):  # El comando, que se quedo sin su Moss.
                os.kill(pid, signal.SIGKILL)

    def check_resume(self):
        """Reanuda y regresa (stderr, el cuerpo de la primera peticion)."""
        ran = self.ran()
        files = self.files()
        for path in files:
            json.loads(path.read_text(encoding="utf-8"))
        out, err, requests = self.finish([{"content": "Aqui sigo."}], "sigue")
        if out != "Aqui sigo.\n" or len(requests) != 1:
            raise Fail("al reanudar: %r, %d peticiones" % (out, len(requests)))
        check_history(requests[0]["messages"])
        if self.ran() != ran:
            raise Fail("se volvio a correr un comando: %s, antes %s" % (self.ran(), ran))
        if list(self.sessions.glob("*.tmp")):
            raise Fail("quedo un archivo temporal")
        now = self.files()
        if len(now) != 1 or files and now != files:
            raise Fail("las sesiones son %s, antes %s" % (now, files))
        return err, requests[0]

    def close(self):
        for pid in e2e.alive_in(self.project):
            os.kill(pid, signal.SIGKILL)
        shutil.rmtree(self.work, ignore_errors=True)


def run_case(moss, case):
    world = World(moss)
    try:
        world.config(**case.get("config", {}))
        if "first" in case:
            world.finish(case["first"], "primer turno", case.get("server", ()))
        world.kill(case["script"], case["when"], case.get("server", ()))
        if case.get("nothing"):
            if world.files():
                raise Fail("se guardo una sesion sin ninguna respuesta")
            if "No hay sesiones guardadas" not in world.check_resume()[0]:
                raise Fail("no dijo que no habia sesiones")
            return
        if len(world.files()) != 1:
            raise Fail("no se guardo la sesion")
        err, body = world.check_resume()
        text = json.dumps(body["messages"], ensure_ascii=False)
        for want in case["seen"] + [RESUMED] + ([INTERRUPTED] if case.get("interrupted") else []):
            if want not in text:
                raise Fail("al reanudar falta %r en:\n%s" % (want, text))
        if not case.get("interrupted") and INTERRUPTED in text:
            raise Fail("dice que algo se interrumpio:\n%s" % text)
        if case.get("unsent") and ("el que se corta" not in err or "el que se corta" in text):
            raise Fail("el mensaje sin respuesta no regreso:\n%s" % err)
    finally:
        world.close()


def run_anywhere(moss, delay):
    world = World(moss)
    try:
        world.config()
        world.kill(ANYWHERE, delay)
        world.check_resume()
    finally:
        world.close()


def main():
    if len(sys.argv) != 2:
        sys.exit("Uso: python3 -I tools/check-code-kill.py <ruta a moss>")
    moss = Path(sys.argv[1]).resolve()
    jobs = {"kill -9 %s" % case["name"]: (run_case, case) for case in CASES}
    jobs.update({"kill -9 a los %.2f s" % at: (run_anywhere, at)
                 for at in (0.1 + i * 0.25 for i in range(12))})
    failed = False
    with ThreadPoolExecutor(max_workers=4) as pool:  # Cada uno en su carpeta y su puerto.
        running = {name: pool.submit(run, moss, what) for name, (run, what) in jobs.items()}
        for name, job in running.items():
            try:
                job.result()
                print("bien: %s" % name, flush=True)
            except Fail as e:
                failed = True
                print("FALLO: %s: %s" % (name, e), flush=True)
    if failed:
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
