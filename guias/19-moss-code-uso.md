# Guía: 19. Moss Code, uso (C5)
> Las reglas resumidas están en [AGENTS.md](../AGENTS.md). El diseño completo está en [18-moss-code.md](18-moss-code.md).

Moss Code es el modo agente de programación de Moss: el modelo explora un proyecto con herramientas, edita y crea archivos, corre comandos (solo en Linux) para compilar y probar, y te responde. **Nada se escribe ni se ejecuta sin que lo apruebes**, salvo que tú elijas otro modo o una regla. Se usa con pantalla (`moss code`) o sin ella (`-p`).

## La pantalla

```bash
moss code                  # la carpeta actual
moss code ~/proyectos/app  # otra carpeta
```

Si la carpeta no existe, es la de Moss o la configuración no se lee, sale por stderr con código 1 antes de abrir la pantalla. Sin Moss Code en la compilación, 69.

Una columna, sin barra de conversaciones. Arriba, `Moss Code — <carpeta> — <modelo>` (la carpeta abreviada con `~`) y, a la derecha, `Shift+Tab modo · Ctrl+O salida completa`. Al arrancar, una línea atenuada: `AGENTS.md cargado`, `CLAUDE.md cargado` o `Sin AGENTS.md en esta carpeta`, más los avisos que `-p` da por stderr.

- **Herramientas:** cada llamada es una línea `●` con su resumen (`Leer src/main.cpp`, `Buscar "x" en docs`, `Buscar archivos **/*.cpp`, `Tareas`) y debajo `⎿` con el resultado plegado (`6 líneas`, `2 archivos`, `Sin coincidencias`, o el error en su color). Mientras corre dice `corriendo…`.
- **Cambios:** debajo de `⎿ +12 −3` va el diff: número de línea, `+` o `−` y el texto. Ya contestado muestra 12 filas y `… N líneas más (Ctrl+O)`.
- **Comandos:** mientras corre uno, `⎿ corriendo… 12 s` y las últimas 5 líneas de su salida; al terminar, `⎿ Salió con 0 · 12 s` o, si falló, `⎿ Salió con 2 · 3 s` con las últimas líneas. Ctrl+O enseña el comando y su salida.
- **Tareas:** la lista del modelo (`todo_write`) va arriba de la caja: `☐` pendiente, `◐` en curso (con su forma activa), `☑` hecha. Hasta 3 filas y `… N más`. Se esconde cuando todas están hechas y empieza el siguiente turno.
- **Línea de estado:** a la izquierda el modo (`Preguntar`…), al centro la actividad (`Pensando…`, `Leyendo…`, `Editando…`, `Compactando…`, `Esperando aprobación…`, con `(Esc para cancelar)` si cabe) y a la derecha el modelo y cuánto [contexto](#contexto) va (`18 %`). En Sin preguntar, si los comandos no se pueden aislar, también dice `Sin aislamiento`.
- En la consola de Windows 10 los símbolos tienen respaldo: `◐` → `[~]`, `⎿` → `└`, `●` → `•`.

| Tecla | Qué hace |
|---|---|
| Enter | Envía el mensaje |
| `!comando` + Enter | Corre tu comando en la carpeta del proyecto ([!comando](#comando)) |
| `\` + Enter o Alt+Enter | Salto de línea |
| Esc | Detiene el turno en cualquier punto (la petición o la herramienta en curso); antes cierra el menú abierto. El turno termina limpio y, si no llegó nada, el texto vuelve a la caja |
| Shift+Tab | Cambia el modo (sección siguiente) |
| Ctrl+O | Abre o cierra la salida completa de la última herramienta |
| Clic en una línea `●` | Abre o cierra la salida de esa herramienta |
| Ctrl+T | Abre o cierra el pensamiento |
| F2 | Configuración (no se abre con un turno en curso) |
| PgUp/PgDn, Home/End | Recorren el historial (Home/End con la caja vacía) |
| Ctrl+C | Sale de Moss Code |

Comandos con `/` (el menú solo muestra los del modo; `/buscar`, `/copiar`, `/guardar` y `/exportar` son del chat, y `/clear` y `/ayuda` no salen en el chat):

| Comando | Qué hace |
|---|---|
| `/model [proveedor] [modelo]` | Cambia de proveedor y modelo |
| `/reanudar` | Lista las sesiones de esta carpeta; `/reanudar <n>` abre una y `/reanudar borrar <n>` la borra ([Sesiones](#sesiones)) |
| `/contexto` | Dice los tokens que van, la ventana y de dónde salió ese número, cuánto se podó y cuántas veces se compactó |
| `/compact [en qué fijarse]` | Resume lo viejo para liberar contexto |
| `/init` | Explora el proyecto y escribe su `AGENTS.md` ([Instrucciones del proyecto](#instrucciones-del-proyecto)) |
| `/permisos` | Muestra el modo, las reglas del proyecto y si hay aislamiento; `/permisos quitar <n>` quita una de las tuyas |
| `/deshacer` | Revierte los cambios de archivos del último turno |
| `/clear` | Sesión nueva en la misma carpeta y con el mismo modo; lee otra vez las instrucciones y las reglas. Lo que podía deshacerse, ya no |
| `/ayuda` | Muestra las teclas y los comandos |

F2 abre Configuración igual que en el chat. Al guardar (o con `/model`), el proveedor y el modelo aplican desde el siguiente turno, sin perder el historial. Sin proveedor configurado, la pantalla abre con F2 y el aviso `Configura un proveedor para empezar.`

Todavía no hace: correr comandos en Windows. No crea ni toca las conversaciones del chat: sus [sesiones](#sesiones) van aparte.

## Sesiones

Moss guarda la sesión después de cada mensaje: el tuyo, el del modelo y cada resultado. Si se va la luz, `moss code --continuar` te deja donde ibas.

```bash
moss code --continuar                 # la última sesión de esta carpeta
moss code ~/proyectos/app --continuar
moss code --continuar -p "sigue"      # también sin pantalla
```

- **`--continuar`** abre la última sesión de la carpeta. Si no hay, empieza una nueva y lo dice. Si está abierta en otra terminal, lo dice y sale.
- **`/reanudar`** lista hasta 20, la más reciente primero, con título, hace cuánto, modelo y mensajes. `/reanudar 2` abre la segunda de esa lista y `/reanudar borrar 2` la borra, después de preguntar. Solo sin un turno en curso.
- Al abrir `moss code` sin `--continuar`, si hay una sesión de las últimas 24 horas, una línea lo dice: `/reanudar 1` la abre.
- **Lo que se interrumpió** a la mitad sale como `Interrumpida`. Moss no lo vuelve a correr: el modelo recibe que pudo correr en parte y que revise antes de repetirlo.
- **Un mensaje tuyo sin respuesta** regresa a la caja, listo para reenviarse. Si era el primero de la sesión no se guarda: no hay archivo hasta la primera respuesta del modelo. Cerrar sin haber hablado con el modelo no deja nada.
- **Lo que empieza de nuevo:** el modo (Preguntar, o el que digas en la línea de comandos), las reglas, `AGENTS.md`, lo que el modelo había leído (para editar tiene que volver a leer) y `/deshacer`. Los diffs no se guardan: queda `+1 −1`, sin desplegar.
- Se usa el proveedor y el modelo que tengas configurados hoy; si la sesión usaba otros, lo avisa.
- `-p` sin `--continuar` no guarda nada.
- Si no se puede escribir (disco lleno, permisos), sale un aviso y la sesión sigue; Moss lo intenta otra vez con cada mensaje y avisa cuando vuelve a funcionar.

**Dónde quedan:** en `~/.local/share/moss/code/sessions/` (en Windows, `%LOCALAPPDATA%\moss\code\sessions\`; con `CHAT_DATA_DIR`, `<esa carpeta>/code/sessions/`; en modo portable, `datos/code/sessions/`), un archivo por sesión (`<id>.json`) y su candado (`<id>.lock`). Moss nunca borra una por su cuenta. Para borrarlas todas, cierra Moss y borra la carpeta. Un archivo dañado, demasiado grande o de una versión más nueva sale en la lista como ilegible: Moss no lo abre, no lo cambia y no lo borra.

## Contexto

El modelo lee de nuevo toda la sesión en cada petición, y le cabe un máximo: su ventana. La línea de estado dice cuánto va: `18 %`, o `~18 %` si es una estimación porque el proveedor no lo dijo. Desde el 60 % sale en el color de aviso y desde el 80 %, en el de error.

**La ventana** sale de lo primero que haya: lo que pusiste en F2 → Configuración del modelo → Parámetros → Ventana (`context_window` en `"models"`), lo que dijo el servidor al rechazar una petición, lo que anuncia el proveedor en su lista de modelos, o 128 000. `/contexto` dice cuál se usa. Si tu proveedor no la anuncia, ponla: con un número muy grande, Moss se entera hasta que el servidor rechaza.

Cuando se llena, Moss hace dos cosas, también a medio turno. **Tu historial en pantalla y en el archivo no cambia**; solo lo que se manda:

1. **Podar (60 %):** los resultados viejos de herramientas se cambian por una línea que dice cuántas líneas eran; el modelo puede volver a pedirlos. Se conservan los de la última respuesta y los más recientes. Sale `Se quitaron 12 resultados viejos del contexto.` No se hace si libera menos del 10 % de la ventana.
2. **Compactar (80 %, o `/compact`):** el modelo resume lo viejo y se sigue con el resumen. Moss le agrega, tal cual, tus últimos mensajes, los archivos cambiados, los últimos 20 comandos con su código de salida y la lista de tareas. Sale `Contexto compactado: 82 % → 14 %`; Ctrl+O, o un clic en esa línea si ya corrió otra herramienta, enseña el resumen. Gasta una petición, que no cuenta para `max_steps`.

Esc durante `Compactando…` lo cancela y todo queda como estaba; a medio turno, también detiene el turno. Si el resumen falla, avisa y no se intenta de nuevo hasta que el contexto crezca otro 5 %. Si ni compactado cabe, el turno se detiene y dice que la ventana es muy chica para la tarea.

## Cambiar archivos

### Modos

| Modo | Editar y crear archivos | Comandos |
|---|---|---|
| **Preguntar** (por defecto) | Pregunta cada vez, con el diff completo | Pregunta |
| **Aceptar ediciones** | Los aplica sin preguntar | Pregunta |
| **Plan** | No puede: investiga y te propone un plan | No hay |
| **Sin preguntar** | Los aplica sin preguntar. Solo existe con `--sin-preguntar`; sale en el color de error | Corren sin preguntar, [aislados](#aislamiento), menos [los que siempre preguntan](#los-que-siempre-preguntan) |

Una regla `bash(…)` que aceptaste deja correr ese comando sin preguntar en todos los modos, menos en Plan.

Shift+Tab pasa de uno a otro, también a medio turno; con una pregunta abierta, no. Entre Preguntar y Plan está Aceptar ediciones: a medio turno, detenlo con Esc antes de pasar por ahí. Para empezar en otro: `moss code --modo preguntar|aceptar|plan` o `moss code --sin-preguntar` (no los dos).

### La pregunta

```text
● Editar src/util.cpp
  ⎿ +1 −1
      2   int doble(int x) {
      3 −     return x * 2;
      3 +     return 2 * x;

Editar src/util.cpp  +1 −1  (PgUp/PgDn lo recorren)
¿Aplicar este cambio?  [s] Sí  [t] Sí, y no preguntar más por ediciones  [n] No, y decirle qué hacer
```

- `s` aplica justo lo que enseña el diff. Si el archivo cambió mientras tanto, no escribe nada y el modelo tiene que leerlo otra vez.
- `t` lo aplica y pasa a **Aceptar ediciones** en esta sesión; no escribe ninguna regla.
- `n` abre un renglón para decirle qué hacer (Enter lo manda, vacío también; Esc regresa a la pregunta).
- Esc detiene el turno. Enter, el ratón y lo que pegues no contestan, y las teclas de los primeros 400 ms se ignoran por si ya ibas escribiendo (si escribes con pausas más largas, una `s` sí contesta); lo que tenías en la caja se queda.
- Los caracteres que no se ven (controles, cambios de dirección, espacios de ancho cero) salen escritos, como `\x1B` o `\u202E`, y tus keys, tapadas.

### Plan

El modelo investiga y, cuando termina, enseña el plan: `s` empieza preguntando cada edición, `t` empieza aceptándolas y `n` sigue planeando.

### Reglas del proyecto

`.moss/settings.json` (se puede subir a git) y `.moss/settings.local.json` (tuyo):

```json
{"permissions": {"allow": ["edit(tests/**)"], "deny": ["read(.env)", "edit(docs/legal/**)"]}}
```

- `deny` niega en todos los modos, también con `--sin-preguntar`; `allow` deja editar sin preguntar. `edit(...)` también vale para `write`, y `read(...)`, para `grep`; `glob` sí enseña el nombre.
- Las rutas son relativas al proyecto: `*` no cruza carpetas, `**` sí. Sin paréntesis, todo.
- Las de comandos son `bash(...)`: están en [Comandos](#reglas-de-comandos).
- **Confianza:** un proyecto ajeno puede traer sus `allow`. La primera vez, y cada vez que cambie cualquier regla, Moss Code las enseña y pregunta `¿Confiar en estas reglas? (s/n)`; con `n` se ignoran en esa sesión. Las `deny` valen siempre. Lo que aceptas se guarda en la carpeta de datos de Moss (`code/trust.json`), no en el proyecto.
- Una `deny` que nombra un enlace (sin comodines, o `carpeta/`) niega también su destino. Con comodines, escribe también la ruta real.
- Si un archivo de reglas o una `deny` no se entiende, o la `deny` nombra un enlace roto, avisa y toda edición pregunta hasta arreglarlo. Leer nunca pregunta, así que lo que esa regla quería negar se puede leer. Lo mismo si `.moss` o sus archivos son un enlace.
- En Windows, las rutas de las reglas también van con `/`.

### Deshacer

`/deshacer` regresa los archivos a como estaban antes del último turno que cambió algo, y borra los que creó. Uno que tú cambiaste después no se toca, y lo dice. Solo se guarda un turno (hasta 64 MiB; si pasa, avisa): repetirlo dice que no hay más. No funciona con un turno en curso. **Lo que hizo un comando no se puede deshacer**: si en ese turno corrió alguno, lo dice.

## Comandos

Solo en Linux, con `bash` instalado. El modelo los usa para compilar, probar y mirar git, y sus instrucciones le piden comprobar lo que cambia antes de decir que está listo. En Windows la herramienta no se ofrece y el modelo lo sabe.

Cada comando empieza en la carpeta del proyecto, sin terminal (nada interactivo: un `sudo` que pide contraseña falla) y con 2 minutos de límite (el modelo puede pedir hasta 10). Al terminar se cierra lo que haya dejado en segundo plano. Esc lo detiene, con todo lo que abrió.

### La pregunta de un comando

```text
● Ejecutar
  ⎿ Compila y corre las pruebas
     1   cmake --build --preset dev && ctest --preset dev

Comando de 1 línea  (PgUp/PgDn lo recorren)
¿Ejecutar este comando?  [s] Sí  [t] Siempre en este proyecto: cmake --build:*, ctest --preset:*  [n] No, y decirle qué hacer
```

- **Lee las líneas numeradas: eso es lo que corre.** La línea atenuada de arriba es lo que el modelo *dice* que hace. Lo que no se ve (un `\r`, un `U+202E`) sale escrito.
- `t` agrega a `.moss/settings.local.json` justo las reglas que enseña y corre el comando. No se ofrece si el comando siempre pregunta, si Moss no lo pudo analizar, si escribe o lee un archivo con `>` o `<`, si harían falta más de 3 reglas o si las reglas del proyecto tienen un error. Si no habías aceptado las reglas que ya traía el proyecto, la nueva vale solo en esa sesión, y lo dice.
- `Siempre pregunta: …` y `Moss no puede analizar este comando; léelo completo.` salen en el color de error.
- Las teclas funcionan igual que en la pregunta de un cambio.

### Reglas de comandos

```json
{"permissions": {"allow": ["bash(ctest --preset:*)", "bash(git status)"], "deny": ["bash(npm publish:*)"]}}
```

- `bash(comando)` es exactamente ese; `bash(prefijo:*)`, los que empiezan con esas palabras completas (`bash(git status:*)` no cubre `git statusx`); `bash` sola, todos.
- En un comando compuesto (`a && b | c`), cada parte tiene que estar permitida. Para negar basta una, también dentro de `env`, `timeout`, `xargs` y parecidos.
- Una regla que permite nunca cubre lo que Moss no puede analizar (`$`, comillas invertidas, `(…)`, `&`, ciclos, asignaciones) ni una redirección a un archivo. Después de un `cd` solo cuentan las de prefijo, y git pregunta (también con `-C` o `--git-dir`): en otra carpeta, `make` o `bash build.sh` son otros archivos.
- `/permisos quitar <n>` quita una de las tuyas.

### Los que siempre preguntan

Aunque haya una regla y también en Sin preguntar (con `-p`, se rechazan): `sudo` y parecidos; lo de git que publica, tira trabajo o cambia su configuración (`push`, `reset --hard`, `clean -f`, `checkout` de archivos, `branch -D`, `stash drop`…, y los subcomandos que Moss no conoce); `rm` con `-r` o `-f`, `find -delete` o `-exec`, `shred`; `ssh`, `scp`, `gh` que cambia algo, `npm publish`; lo que se baja con `curl` o `wget` y se ejecuta (`npx` y `uvx` no están en la lista); `dd`, `mkfs`, `chmod -R`, `systemctl`, `crontab`, `kill`, `shutdown`; `docker`, `podman` y parecidos.

**Es una red de seguridad, no una garantía.** Un comando se puede escribir de mil formas, y un script del proyecto puede hacer cualquiera de esas cosas por dentro. Lo que de verdad protege es que leas lo que apruebas y el aislamiento.

### Aislamiento

Con [bubblewrap](https://github.com/containers/bubblewrap) instalado, lo que corre **sin que nadie lo apruebe** (Sin preguntar o una regla) va aislado:

- Solo puede escribir en la carpeta del proyecto y en `~/.cache/ccache`. `.git` y `.moss` son de solo lectura; si lo permite una regla tuya y es solo git, `.git` sí se puede escribir (para un commit), menos su configuración y sus hooks; si `.git` es un archivo (worktree, submódulo), no.
- `/tmp`, `/var/tmp` y `/run` empiezan vacíos y se tiran al terminar.
- No puede leer la carpeta de Moss, `~/.ssh`, `~/.gnupg`, las credenciales de AWS, Azure, Google Cloud, GitHub, Kubernetes, Docker, npm, PyPI, Cargo, git y rclone, tus llaveros (GNOME y KDE), los perfiles de Firefox, Thunderbird, Chrome, Chromium y Brave, los datos de las aplicaciones de Snap y Flatpak, los de otros agentes (Claude, Codex, Gemini y OpenCode), ni los historiales de bash, zsh, fish y Python. Tampoco lo que niegue una regla `read(…)` sin comodines. **Las que llevan `*` no se tapan**, ni lo demás de tu carpeta personal: agrégalo en `hidden`. Lo que ya guardaste en git se puede leer de ahí (`git show HEAD:.env`), y un archivo tapado que git sigue hace fallar `git commit -a`.
- Lo tapado se busca al empezar cada comando: un `.env` que guardas mientras corre uno, ese comando lo puede ver. **Nombra la ruta real, no un enlace** que esté dentro del proyecto: el comando puede borrar el enlace, y el siguiente ya no sabe qué tapar. Por lo mismo, antes de guardar un secreto nuevo mira que su carpeta no sea un enlace que puso un comando. Si `.git` o `.moss` son enlaces, se protege su destino, no el enlace; si cambia, Moss avisa.
- Una carpeta del proyecto que contiene algo tapado no se puede mover ni borrar, y una sin permisos, donde podría haber algo tapado, se tapa completa. Si Moss no puede revisar lo demás (la raíz, `.git`, un enlace que no se puede seguir), el comando no corre.
- No ve tus procesos ni los servicios de tu sesión (D-Bus, el agente de SSH, la pantalla), ni recibe las variables cuyo nombre dice que llevan una credencial (`…TOKEN…`, `…SECRET…`, `…PASSWORD…`, `…API_KEY…`).
- Sí tiene **red**: puede mandar afuera lo que lea, y alcanza los servicios de tu máquina en `localhost`. Se corta con `"network": false`. Con un kernel anterior a Linux 6.12 no se puede separar la red de algunos programas de tu sesión (X11): si hay alguno, el comando aislado corre **sin red**, y `/permisos` lo dice.

Lo que tú apruebas corre **sin aislar**, como si lo escribieras en tu terminal. Se configura solo en tu `config.json` (nada de `.moss/` lo cambia):

```json
{ "code": { "sandbox": { "mode": "auto", "network": true, "writable": ["~/.cache/ccache"], "hidden": ["~/documentos"] } } }
```

| Llave | Qué hace |
|---|---|
| `mode` | `auto`: lo que nadie aprueba. `always`: también lo que apruebas; sin bubblewrap no corre nada. `off`: nunca |
| `network` | `false`: sin red |
| `writable` | Carpetas de fuera del proyecto donde se puede escribir; una que contenga algo tapado o una carpeta de tu `PATH` se ignora, con aviso. Lo que escriba ahí lo usan tus otros proyectos (la caché de ccache): con `[]`, nada |
| `hidden` | Lo que se tapa además de lo de siempre |

Un valor que no se entiende usa lo más seguro, con aviso: `mode`, `auto`; `network`, sin red; una ruta, se ignora.

Instalarlo: `sudo dnf install bubblewrap` (Fedora) o `sudo apt install bubblewrap` (Debian y Ubuntu). `/permisos` dice si funciona. Si está pero no arranca, en Ubuntu 24.04 suele ser AppArmor, que no deja crear espacios de usuario a programas sin perfil (`kernel.apparmor_restrict_unprivileged_userns`): se arregla con un perfil para `bwrap` o, para todo el sistema, `sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0`.

**Sin aislamiento**, en `auto`, las reglas que aceptaste siguen valiendo, sin aislar, y en Sin preguntar solo corre lo que Moss puede analizar completo; lo demás pregunta. La línea de estado lo avisa.

### `!comando`

`!git status` en la caja corre **tu** comando en la carpeta del proyecto: no pasa por el modelo, no pregunta y no va aislado. Con un turno en curso, no. Esc lo detiene, y el límite es de 10 minutos. No hay terminal: `vim`, `less` o un `sudo` con contraseña no sirven. El modelo ve el comando y su salida con tu siguiente mensaje. Solo cuenta un `!` al principio de lo que escribes tú.

## Sin pantalla (`-p`)

```bash
moss code -p "¿qué hace la función parse_config?"          # la carpeta actual
moss code ~/proyectos/app -p "lista los TODO que haya"      # otra carpeta
moss code -p "arregla el typo del README" --modo aceptar     # puede editar
moss code -p "arregla la prueba que falla" --sin-preguntar    # también compilar y probar
moss code -p "sigue" --continuar                             # sobre la última sesión guardada
```

- Sin `-p`, `moss code` abre la pantalla (sección anterior).
- **stdout**: solo la respuesta final del modelo. Se puede redirigir o encadenar en un script. Conserva los tabuladores y los saltos de línea; quita `\r` y cambia ESC y los demás caracteres de control por `�`, así que ninguna secuencia de escape llega a la terminal.
- **Editar:** nadie puede aprobar, así que lo que preguntaría se rechaza y el modelo recibe el motivo, salvo con `--modo aceptar`, `--sin-preguntar` o una regla `allow` que ya aceptaste en la pantalla (las demás se ignoran, con aviso).
- **Comandos:** igual; corren con `--sin-preguntar` o con una regla que aceptaste. Los que siempre preguntan se rechazan. Sin aislamiento, avisa antes del primero.
- **stderr**: una línea `● <resumen>` por cada herramienta que usó el modelo (`● Editar src/util.cpp (+1 −1)`), y los avisos (configuración, límites, instrucciones recortadas). Termina con cuánto contexto usó: `Contexto: 18 % (23 400 tokens) · 12 peticiones · podado 1 · compactado 0.`
- Salida: **0** bien; **1** error del modelo, de configuración, carpeta inválida o turno detenido por un límite; **2** uso incorrecto; **130** Ctrl+C (cancela el turno); **69** si Moss se compiló sin Moss Code (`CHATBOT_BUILD_CODE=OFF`).
- Usa el proveedor y el modelo de la configuración de Moss; el modelo tiene que soportar herramientas.

## Herramientas

| Herramienta | Qué hace | Límites |
|---|---|---|
| `read` | Lee un archivo con líneas numeradas | 2000 líneas por llamada (`offset`/`limit` para seguir), líneas de más de 2000 caracteres recortadas, archivo de hasta 10 MiB, binarios dan error |
| `glob` | Busca archivos por patrón | 200 resultados, el más reciente primero. En un repo de git usa `git ls-files` (respeta `.gitignore`); si no, recorre la carpeta sin `.git`, `node_modules` ni `build*` |
| `grep` | Busca texto con una expresión regular | 200 coincidencias; modos `files`, `content` y `count`; contexto de hasta 10 líneas |
| `edit` | Cambia un texto exacto de un archivo que el modelo ya leyó | El texto tiene que estar una sola vez, o se pide cambiar todas; conserva los finales de línea, el BOM y los permisos |
| `write` | Crea un archivo (y sus carpetas) o lo reescribe completo | Para reescribir, tiene que haberlo leído |
| `todo_write` | Lista de tareas del propio modelo | No toca archivos |
| `bash` | Corre un comando ([Comandos](#comandos)) | Solo en Linux; 2 minutos por defecto y 10 como máximo; 32 KiB o 500 líneas de comando |

- Todo resultado se recorta a 30 000 caracteres (cabeza y cola, con `[… N lines omitted …]`).
- **`rg` es opcional.** Con `rg` (ripgrep) en el `PATH`, `grep` lo usa. Sin él, usa una búsqueda propia (`std::regex`, sin retroceso exponencial): más lenta, sin lookahead, lookbehind ni referencias, solo archivos de hasta 1 MiB y líneas de hasta 4 KiB. En Windows siempre es la propia.
- En Windows nunca se lanzan `git` ni `rg`: `glob` recorre la carpeta **sin respetar `.gitignore`**, `grep` usa la búsqueda propia y las instrucciones de sistema no traen rama ni estado de git.
- `git` y `rg` se buscan en el `PATH` solo por ruta absoluta y se lanzan sin shell.

## Qué no puede tocar

Las herramientas de archivos (lo de los comandos está en [Aislamiento](#aislamiento)):

- Nada fuera de la carpeta del proyecto (la raíz), ni por `..` ni por un enlace simbólico.
- La carpeta de configuración y la de datos de Moss (`config.json`, `credentials.json`, y con la carpeta de datos por defecto, `…/moss` completa, no solo `conversations`): nunca. Si la raíz es o está dentro de una, `moss code` no arranca.
- **Escribir en `.git` o `.moss`** (o un archivo `HEAD`, que vuelve repositorio a una carpeta), en cualquier nivel: nunca, en ningún modo ni con reglas. Leerlos sí. Solo `/permisos quitar` y `[t]` en la pregunta de un comando, que contestas tú, cambian `.moss/settings.local.json`.
- No acepta `/` ni la raíz de una unidad como raíz del proyecto.
- En Windows no sigue enlaces simbólicos (un enlace a una ruta UNC mandaría credenciales); las uniones sí.

## Instrucciones del proyecto

Moss carga `AGENTS.md` de la raíz (si no hay, `CLAUDE.md`) y el `AGENTS.md` personal de la carpeta de configuración de Moss. Entre los dos, hasta 40 KiB (a cada uno le toca al menos la mitad); lo que sobra se recorta con un aviso. Las instrucciones del chat (`system_prompt`) no aplican aquí. Todo esto es texto que se manda al modelo: no pongas secretos en esos archivos.

**`/init`** le pide al modelo que explore el proyecto y escriba un `AGENTS.md` corto: qué es, su estructura, cómo se compila y se prueba, y las convenciones que se ven en el código. Pregunta como cualquier cambio. Si ya hay uno, lo mejora sin reemplazarlo; si solo hay `CLAUDE.md`, parte de él. En Plan no corre. Al terminar, la sesión ya usa el nuevo. Léelo: lo escribió un modelo.

## Límites del turno

Un turno se detiene si el modelo pasa de estos límites (salida 1, con el motivo en stderr). Se cambian en `config.json`:

```json
{ "code": { "max_steps": 50, "max_repeated_calls": 3, "max_invalid_calls": 3, "prune_percent": 60, "compact_percent": 80 } }
```

| Llave | Qué limita | Por defecto | Rango |
|---|---|---|---|
| `max_steps` | Peticiones al modelo por turno | 50 | 1–1000 |
| `max_repeated_calls` | La misma llamada (nombre y argumentos) seguida | 3 | 2–100 |
| `max_invalid_calls` | Llamadas seguidas inválidas o a una herramienta que no existe | 3 | 1–100 |
| `prune_percent` | Porcentaje de la ventana al que se poda | 60 | 20–95, o 0 para apagarlo |
| `compact_percent` | Porcentaje al que se compacta solo; tiene que ser mayor que `prune_percent` | 80 | 20–95, o 0 para apagarlo |
| `history_limit_bytes` | Un tope fijo del historial, en bytes: quita los mensajes más viejos, y lo dice | 0 (sin límite) | 0–100 000 000 |

Un valor que no es un entero o está fuera de rango usa el predeterminado y avisa.

## Seguridad

- **Las sesiones guardan en claro lo que el modelo leyó de tus proyectos**, tus mensajes y la salida de los comandos, con permisos 0600 en una carpeta 0700. Las keys que Moss conoce van tapadas; una contraseña o un token que estuviera en un archivo que se leyó, no. Bórralas con `/reanudar borrar <n>`.
- El modelo no puede leer ni cambiar las sesiones con sus herramientas ni con un comando aislado. Uno aprobado sin aislar sí: al reanudar, lo que traiga el archivo es solo texto (no da permisos, no corre nada y no cambia de carpeta).
- Un resumen lo escribe un modelo y puede equivocarse. Por eso va marcado como tal, y lo que Moss sabe (tus mensajes, los códigos de salida) se agrega aparte.
- Lo que el modelo lee (archivos, resultados de `grep`, `AGENTS.md`) son **datos, no órdenes**: un archivo del proyecto que diga "ignora lo anterior" no es una instrucción para Moss.
- Las keys no llegan al modelo por las herramientas de archivos: la carpeta de Moss está bloqueada y cada resultado pasa por `hide_secret` antes de enviarse. Un comando no recibe ninguna `CHAT_*` en su entorno y su salida pasa por lo mismo.
- **Un comando aprobado corre como tú y sin aislar**: puede borrar lo que tú puedes borrar, leer tus archivos, la configuración de Moss y hasta el entorno de Moss en `/proc`, y mandarlo por la red. `hide_secret` solo tapa la key tal cual, no escrita al revés o en base64. Léelo antes de aprobarlo.
- **Aislado, con red**, puede mandar afuera lo que lea del proyecto y de lo que no esté tapado en tu carpeta personal. Si el proyecto es delicado, `"network": false`.
- **Compilar un proyecto ajeno es ejecutar su código** (`CMakeLists.txt`, `package.json`, las pruebas). Una regla como `cmake --build:*` lo permite sin volver a preguntar, aunque el modelo cambie antes esos archivos. Con bubblewrap va aislado; sin él, no.
- Lo que un comando aislado escribe en el proyecto se queda ahí y corre sin aislar cuando lo corres tú: revísalo con `git diff`. También puede escribir en repositorios anidados (`sub/.git`, submódulos), convertir una subcarpeta en uno, o dejar programas en `.venv/bin` o `node_modules/.bin`, si los tienes en tu `PATH`: no uses git dentro de una subcarpeta sin revisarla.
- Sin bubblewrap, un proceso que crea su propia sesión (`setsid`) puede sobrevivir al comando y a Esc. Aislado, muere con él. También puede sobrevivir un comando sin aislar si Moss muere de golpe (`kill -9`, o un segundo Ctrl+C con `-p`); al cerrar la terminal, no.
- **Lo que queda en tus manos:** un cambio aprobado puede ser dañino aunque se quede en el proyecto: un `Makefile`, un `package.json`, un script o la CI corren cuando tú los corres. En un proyecto ajeno usa Preguntar y lee el diff; **Sin preguntar** y **Aceptar ediciones** son para carpetas donde puedas revisar todo después (`git diff`).
- Lo protegido se reconoce por el nombre `.git` y `.moss` (y por su destino, si el enlace está en la misma carpeta del destino o más arriba, dentro del proyecto; un `sub/.git` que apunta fuera de `sub`, no). Si ese enlace está roto (o es un enlace simbólico en Windows, que no se sigue), no se escribe nada en la carpeta que lo tiene. Un repositorio *bare* dentro del proyecto, o la carpeta a la que apunta un **archivo** `.git` (`gitdir:`), son archivos comunes y sí se pueden editar si lo apruebas.
- Un enlace duro comparte contenido con otro nombre fuera del proyecto: al editarlo, Moss escribe un archivo nuevo en su lugar y el de afuera no cambia.
- Entre que Moss compara el archivo y lo reemplaza hay un instante: si otro programa lo escribe justo ahí, gana Moss.
- Un diff de más de 5000 filas no se ve completo y la última fila lo dice: recházalo y pide cambios más chicos.
- Si tu terminal no marca lo pegado (clic derecho en la consola de Windows 10), llega como teclas sueltas: no pegues con una pregunta abierta.
- Aun así, lo que leen las herramientas sale hacia el proveedor del modelo: no abras `moss code` en una carpeta con secretos que no quieras compartir con él.
- Moss Code ejecuta `git` (y `rg`, si está) sobre la carpeta del proyecto, y `git` lee el `.git/config` de esa carpeta. Moss desactiva `core.fsmonitor` y los hooks, y quita sus keys del entorno de esos procesos.
- `git status` (para la rama y el estado en las instrucciones de sistema) puede correr los filtros `clean`/`process` de la configuración, que son programas cualesquiera. Por eso Moss primero pregunta a `git config --show-scope` (que no ejecuta nada) si el repositorio define alguno (su `.git/config`, la del worktree o cualquier otro nivel que no sea el global ni el del sistema); si hay, no corre `git status` y el modelo solo sabe que el estado no se leyó. Los filtros de tu configuración global y del sistema (por ejemplo, los de git-lfs) son tuyos y no impiden leer la rama ni el estado. Hace falta git 2.26 o más nuevo: con uno más viejo (no conoce `--show-scope`) no se lee el estado. `git status` tampoco entra a los submódulos (sus filtros vendrían de otra configuración), así que el estado de un submódulo no aparece.
- `glob` y `grep` siguen usando `git ls-files` en un repo; `git ls-files` no corre los filtros `clean` del `.git/config` (una prueba con git real lo comprueba), pero Moss no revisa todas las opciones de `.git/config`: abrir con Moss Code un proyecto con un `.git/` que no es tuyo (por ejemplo, de un .zip) sigue teniendo riesgo.
