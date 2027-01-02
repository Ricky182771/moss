# Guía: 18. Diseño de Moss Code
> Las reglas resumidas están en [AGENTS.md](../AGENTS.md). Cómo se usa: [19-moss-code-uso.md](19-moss-code-uso.md).

`moss code` abre Moss en la carpeta de un proyecto: el modelo lee, busca, edita y corre comandos, y tú apruebas lo que cambia algo. Aquí están las decisiones y su porqué. Los números de sección los cita el código.

## 0. Decisiones

| # | Decisión | Por qué |
|---|---|---|
| D1 | Un modo de la TUI, con el motor en una biblioteca sin FTXUI (`CHATBOT_BUILD_CODE`) | Comparte configuración, proveedor, `/model`, F2 y markdown con el chat. El motor aparte sirve también para `moss-rpc` |
| D2 | Leer, buscar y editar en Linux y Windows; comandos, solo en Linux | Windows necesita su propio hito |
| D3 | De uso general, con el flujo de Claude Code | |
| D4 | Se prueba con NVIDIA NIM; los modelos se eligen con la sonda (3.6) | El catálogo gratis cambia |
| D5 | `AGENTS.md` en la raíz; si no hay, `CLAUDE.md`. Más uno personal en la carpeta de configuración | Es el estándar abierto |
| D6 | El pensamiento **se reenvía** en el modo código, con la llave en que llegó | DeepSeek, Kimi, GLM y Qwen responden 400 si falta en los pasos con herramientas. El chat no manda herramientas y nunca lo reenvía |
| D7 | Herramientas e instrucciones fijas en inglés; la pantalla, en español | Los modelos las usan mejor así |
| D8 | Modos con Shift+Tab: Preguntar, Aceptar ediciones y Plan. Sin preguntar, solo con `--sin-preguntar` | No se llega por accidente al más peligroso |
| D9 | Reglas en `.moss/settings.json` (proyecto) y `.moss/settings.local.json` (tuyo), con la sintaxis de Claude Code | |
| D10 | `bash -c` para lo que pidió el modelo y se permitió, y lo tuyo con `!` | Es lo que el modelo espera; es la excepción a "procesos sin shell" |
| D11 | Sesiones en `code/sessions/`, con su propio formato | No salen en el chat, y un Moss viejo no las ve |
| D12 | `grep` con `rg` si está; si no, una búsqueda propia con límites | |
| D13 | Pocas herramientas: git, compilar y probar van por `bash` | Cada una manda su esquema en cada petición, y los modelos chicos eligen peor entre más haya |
| D14 | Las instrucciones obligan a comprobar lo que se cambió, o a decir que no se comprobó | |
| D15 | Una lista fija de comandos que siempre preguntan, aunque haya regla (5.4) | |
| D16 | Aislamiento con `bwrap`, opcional; por defecto, solo para lo que nadie aprueba (4.2) | |

## 1. La pantalla

Está descrita en [19-moss-code-uso.md](19-moss-code-uso.md#la-pantalla). Sin pantalla (`-p`) nadie puede aprobar: lo que preguntaría se rechaza, salvo reglas aceptadas, `--modo aceptar` o `--sin-preguntar`.

## 2. Arquitectura

- **`chatbot_core`** sabe de tool calling (sección 3), pero no qué herramientas existen.
- **`CodeSession`** (`code/`) es al modo código lo que `Session` al chat: se usa solo desde el hilo de la interfaz, y los trabajos le hablan por `post`.
- **`AgentLoop`** es una máquina de estados en ese hilo: `Idle → Requesting → (por cada llamada: Checking → AwaitingApproval → Running) → Requesting → … → Idle`. La petición, una búsqueda o un comando corren en un hilo de trabajo.
- **`CodeMode`** (`cli/src/code_mode.h`) es la lógica de la pantalla, sin FTXUI. Una `Session` de apoyo sirve solo para F2 y `/model`.

**Invariante:** cada `tool_call` recibe **exactamente un** mensaje `tool` con su id, aunque se rechace, falle o se cancele. Si falta uno, la siguiente petición da 400.

**Límites del turno** (`config.json` → `"code"`): 50 peticiones; la misma llamada 3 veces seguidas; 3 llamadas inválidas seguidas. Los modelos gratis caen en ciclos. Unos argumentos que no son JSON regresan como error para que el modelo corrija, y se guardan como `{}`: el servidor rechazaría los originales en la petición siguiente.

Si la primera petición del turno se cancela, falla o llega vacía, el mensaje del usuario vuelve a la caja, como en el chat.

El núcleo no avisa de sus reintentos: con un 429, la pantalla no dice que está esperando.

## 3. Tool calling en el núcleo

### 3.1 Mensajes

`Message` lleva `tool_calls` (solo `Assistant`; con ellas el texto puede ir vacío y se manda `content: null`), `tool_call_id` (solo `Tool`) y `reasoning` con su llave. `validate_tool_history` revisa el historial antes de mandarlo (error `Config`). Un mensaje `tool` sin contenido es error: quien corre la herramienta pone un texto aunque no haya salida.

### 3.2 La petición

- `RequestOptions {tools, replay_reasoning}`. El esquema va como cadena JSON porque los headers públicos no exponen nlohmann.
- Sin herramientas, el cuerpo es **byte por byte** el del chat, y los `tool_calls` que mande el servidor se ignoran.
- No se manda `parallel_tool_calls`: no todos los modelos lo aceptan. Varias llamadas se corren en orden.
- `tools` y `tool_choice` están reservadas en el JSON avanzado.

### 3.3 El flujo (SSE)

- `ToolCallAccumulator` (puro) junta los pedazos por `index`. Aguanta la llamada completa en un pedazo, varias intercaladas, sin `index` (un `id` nuevo es otra llamada) y `finish_reason: stop` con llamadas: manda que haya llamadas, no el `finish_reason`.
- Un id vacío o repetido pasa a `call_moss_<n>`: hay servidores que los repiten y la validación los rechaza.
- No se reintenta después de ningún delta, tampoco el de una llamada. Con herramientas, el reintento por contexto exige estado HTTP, porque un pedazo de llamada sin nombre no pasa por `on_delta`.
- Una llamada escrita como texto (`<tool_call>` en `content`) no se interpreta: ese modelo no sirve.

### 3.4 El pensamiento (D6)

El núcleo siempre reporta la llave en que llegó (`CompletionInfo::reasoning_key`). Guardarlo y reenviarlo es solo del modo código (`replay_reasoning`). Gemini pide además su `thought_signature`: fuera de alcance.

### 3.5 Recorte del historial

`trim_history` quita grupos: un `User` con todo lo que sigue hasta el siguiente `User`. Así tras el sistema siempre hay un `User` y ninguna llamada queda sin resultado. El modo código poda y compacta (sección 7); el recorte solo aplica con `history_limit_bytes`.

### 3.6 La sonda (para elegir modelos)

`moss-tools-probe <modelo>` corre cuatro escenarios con herramientas falsas: una llamada, dos pasos, varias llamadas y recuperarse de un error. También dice si el modelo exige su pensamiento de regreso. Cómo se corre: [11-compilacion.md](11-compilacion.md). `tools/acceptance.sh` mide con una tarea real fija; su caso límite está en el enunciado, pero no es obvio.

## 4. Herramientas

`read`, `glob`, `grep`, `edit`, `write`, `bash`, `todo_write` y `exit_plan_mode`; sus límites, en [19-moss-code-uso.md](19-moss-code-uso.md#herramientas). Cada una recibe sus argumentos ya validados contra el esquema, `ProjectRoot` y un `CancelToken`, y regresa un `ToolResult`.

**Archivos**

- **La raíz** es la carpeta donde arrancó `moss code`. Lo de fuera se rechaza, también con permiso. No se acepta `/` ni una unidad: sería dejar leer todo el disco.
- **Una sola puerta:** `walk` y `read_file` para leer, y `ProjectRoot::write_file` para escribir. Ninguna herramienta abre archivos por su cuenta. `write_file` vuelve a resolver la ruta, entra carpeta por carpeta sin seguir enlaces y escribe un temporal que cambia por el original.
- **La carpeta de Moss** (configuración y datos) está bloqueada en todos los modos: ahí están las keys. El bloqueo y la pertenencia a la raíz van también por identidad de archivo (dispositivo e inodo; en Windows, volumen y FileId), para que no se salten con mayúsculas ni con un montaje bind.
- **`.git` y `.moss` no se escriben nunca**, en ningún nivel. Un `.git/hooks/…` o un `core.fsmonitor` es ejecutar código, y una regla en `.moss/` es darse permiso. Por lo mismo `write` no crea archivos `HEAD`: con `config`, `objects` y `refs`, una carpeta se vuelve repositorio.
- En Windows no se siguen enlaces simbólicos: uno hacia una ruta UNC mandaría credenciales de red. Las uniones sí.
- **Leer antes de editar:** `edit` y `write` fallan si el archivo no se leyó en la sesión o cambió desde entonces. Evita que el modelo pise cambios tuyos.
- **Preparar y aplicar son dos pasos.** La herramienta arma el cambio (`PreparedChange`), la pregunta enseña ese diff y al aprobar se escribe ese mismo texto, si el archivo sigue igual byte por byte.
- Cancelar mientras se escribe no deja nada a medias: la escritura termina y su resultado dice que se aplicó.

**Búsqueda y procesos**

- `git`, `rg`, `bash` y `bwrap` se buscan por ruta absoluta, saltando lo que esté en la raíz (un `.venv/bin` activado): un comando aislado podría dejar ahí un `bwrap` falso.
- `rg` se lee con `--json`, para que una línea con texto raro no rompa el análisis, y la carpeta de Moss se excluye desde su comando.
- La búsqueda propia usa el motor sin retroceso exponencial de libstdc++ (`__polynomial`): un patrón malicioso no la cuelga.
- **`safe.bareRepository=explicit`** en todo git que lanza Moss o un comando; sin él, `git status` en una carpeta preparada ejecutaba su `core.fsmonitor`. Hace falta git 2.38: el de Ubuntu 22.04 no la conoce.

**Resultados:** 30 000 caracteres como máximo, cabeza y cola. Las keys se tapan antes de cualquier recorte: partida a la mitad, una key ya no se reconoce.

### 4.1 `bash`

- `run_command` (`process/`) es aparte de `run_process`. Cada comando va en su propia sesión (`setsid`): no tiene terminal donde escribir ni pedir contraseña, y se mata la sesión completa, no solo el grupo, porque bash con `set -m` crea grupos nuevos. Se señala antes de recoger al hijo (`waitid` con `WNOWAIT`), para no tocar un PID reciclado.
- Al cancelar, SIGTERM y 1.5 s antes de SIGKILL: así todo el apagado cabe en 2 s. Al destruir la sesión, SIGKILL ya.
- 2 minutos por defecto y 10 como máximo. 32 KiB y 500 líneas por comando: lo que se aprueba se tiene que poder ver completo.
- Entorno sin `CHAT_*`, con `PAGER=cat`, `GIT_EDITOR=true` y `TERM=dumb`, para que nada espere una tecla.
- El `cd` no persiste entre llamadas, y no hay procesos en segundo plano.
- Un comando cancelado contesta con lo que alcanzó a hacer.
- En Windows la herramienta no se ofrece, y las instrucciones lo dicen.

### 4.2 Aislamiento (D16)

Con `bwrap`, un comando que nadie aprobó ve el disco en solo lectura salvo la raíz, y no ve las carpetas privadas ni los procesos de afuera. Se configura en `config.json` → `"code"."sandbox"`, nunca en `.moss/`: un repo ajeno no decide si se aísla. Qué tapa exactamente: [19-moss-code-uso.md](19-moss-code-uso.md#aislamiento).

- **`.git` y `.moss` son montajes propios**, de solo lectura y que no se pueden mover. Proteger solo `.git/hooks` y `.git/config` se saltaba con `mv .git .g2`. Con una regla tuya y solo git, `.git` se escribe, menos lo que git ejecuta o lee como configuración. Solo git: el script de un `cmake --build` permitido podía dejar un `git-rebase-todo` con `exec`.
- Lo privado se tapa al final, por si queda dentro de la raíz. Las rutas se resuelven antes, porque bwrap no monta sobre un enlace. Las `deny` con comodines no se tapan.
- **Lo tapado se protege también de un comando al siguiente.** Renombrar la carpeta que lo contiene, o quitarle los permisos, hacía que el siguiente comando no lo encontrara. Ahora esas carpetas son montajes propios, la que no se puede ver se tapa completa y, si algo no se puede revisar, el comando no corre.
- El entorno se filtra al lanzar bwrap, no con `--clearenv`: adentro, `/proc/1/environ` enseña el del propio bwrap.
- **Los sockets abstractos no se tapan con montajes:** con red, el aislado podía conectarse a X11. Landlock lo impide sin quitar la red (Linux 6.12); con un kernel más viejo y alguno escuchando, el comando corre sin red.
- La prueba de que bwrap funciona corre en el hilo de trabajo al abrir la sesión, y no usa nada del proyecto: si no, un `chmod` bastaba para que la siguiente sesión corriera sin aislar.
- Crear `.git` o `.moss` donde no los había no se puede impedir sin dejar basura en el proyecto: se avisa en pantalla y al modelo.

## 5. Permisos

Viven en `CodeSession` y `CodeMode`, sin FTXUI, para que el RPC los pueda usar.

### 5.1 Modos (D8)

La tabla está en [19-moss-code-uso.md](19-moss-code-uso.md#modos). El orden de `decide_permission` es fijo: ruta, `deny`, lo que solo lee, modo Plan, `exit_plan_mode`, el modo, `allow`, preguntar. En Plan las herramientas de editar no se ofrecen y, si el modelo las inventa, se niegan. El plan se enseña arriba de su pregunta.

### 5.2 Reglas (D9)

- `deny` gana. Una `deny` que no se entiende apaga todas las `allow`: es mejor preguntar de más que dejar pasar lo que se quiso negar.
- **Confianza:** las `allow` de un proyecto se ignoran hasta que las aceptas, y otra vez si cambia cualquier regla (quitar una `deny` también permite más). Sin eso, clonar un repo ajeno bastaría para que se editara sin preguntar. Con `-p` nunca se pregunta: se ignoran, con aviso.
- **Comandos compuestos:** cada parte tiene que estar permitida. Lo que el analizador no entiende con seguridad pregunta.
- Después de un `cd`, una regla exacta no cubre nada: `cd otra && make` no es el `make` que se aceptó. `git -C` y `--git-dir` cuentan igual.
- **`[t]` en una edición** pasa a Aceptar ediciones y no escribe reglas: era más permiso del que se pidió.
- **`[t]` en un comando** escribe la regla en `.moss/settings.local.json`. Solo ofrece prefijos para unos cuantos programas de compilar y probar; para lo demás, el comando exacto: un prefijo genérico permitía demasiado. Las reglas quedan aceptadas solo si las de antes ya lo estaban y el archivo releído trae justo lo esperado.
- Un comando que trae una key no ofrece `[t]`: la regla la escribiría en claro.

### 5.3 La pregunta

- Los primeros 400 ms se ignoran y cada tecla reinicia la cuenta: lo que ya ibas escribiendo no aprueba nada.
- Enseña la ruta real (la del modelo puede ser un enlace), los caracteres que no se ven escritos como `\x1B` o `\u202E`, y el comando en líneas numeradas, también si es una, para que no se confunda con la descripción del modelo.
- Un rechazo regresa al modelo con tu motivo y el turno sigue. Esc lo termina.

### 5.4 Comandos que siempre preguntan (D15)

La lista está en el código (`shell_command.cpp`) y gana sobre `allow` y Sin preguntar. **El analizador es una lista de lo que sí entiende:** en git y `gh`, un subcomando desconocido o un alias siempre pregunta. `git checkout X` también, porque sin mirar el disco no se sabe si `X` es una rama o un archivo. Siempre tendrá huecos: es una red de seguridad, y la protección de verdad es la aprobación y el aislamiento.

## 6. Instrucciones y contexto inicial

Se arman al empezar cada sesión: las fijas (`system_prompt.md`, con una parte con comandos y otra sin ellos), el entorno (carpeta, sistema, fecha, git) y los `AGENTS.md`, hasta 40 KiB entre los dos. El `system_prompt` del chat no aplica.

`git status` puede correr los filtros `clean`/`process` del repositorio, que son programas cualesquiera. Si su configuración define alguno, o si git es anterior a 2.26 y no lo puede decir, no se corre.

## 7. Sesiones y contexto

**El registro y la vista** (`session_record.h`): el registro tiene todos los mensajes y solo crece (salvo un `User` sin respuesta, que sale). Lo que se manda es la vista (`build_view`, pura). Podar y compactar nunca cambian el registro.

**Guardar** (`session_store.h`)

- Después de cada mensaje, en un hilo aparte que se queda con el último estado. Antes de correr o escribir algo se espera a que la respuesta que lo pidió esté en el disco, con un tope de 1.5 s, para que cerrar quepa en 2 s aunque el disco no responda. Si se pulsa Esc y no alcanza a quedar guardada, la herramienta no corre.
- En `code/sessions/` y no en `code/`: ahí está `trust.json`. La carpeta ya estaba bloqueada para las herramientas y tapada en el aislamiento.
- Los resultados se guardan completos; solo al pasar de 64 MiB se recortan los más viejos.
- Las keys de toda la sesión se tapan en cada guardado, también las que ya cambiaste.
- La primera línea del archivo trae lo que necesita la lista, para no leer completas las sesiones grandes.
- El candado es un archivo aparte (`<id>.lock`): el de la sesión se reemplaza en cada guardado.
- Moss no borra ni cambia lo que no entiende: un archivo ilegible tampoco se borra con `/reanudar borrar`.
- `-p` solo guarda con `--continuar`.

**Reanudar**

- Nada se vuelve a correr. Lo que quedó sin resultado, también al cerrar Moss, se marca *interrumpido* y no *cancelado*: pudo terminar, y decir que no corrió haría que el modelo lo repita.
- El modo no se guarda: un archivo editado no puede dar permisos.
- Si la última sesión es de un Moss más nuevo, `--continuar` lo dice y sale; no abre la anterior.

**Contexto** (`context_window.h`, `compaction.h`)

- El uso sale de `include_usage`; sin el dato, se estima a 3.5 bytes por token desde la última medida. La ventana: la que puso el usuario, la que dijo el servidor al rechazar, la de `/models`, o 128 000.
- **Podar al 60 % y compactar al 80 %, también a medio turno:** con un agente, un solo turno es lo que llena el contexto. Si el servidor dice que no cupo, se compacta y se repite una vez.
- El recorte a la mitad del chat no se usa aquí: perdía mensajes sin decirlo.
- El resumen se pide en una conversación aparte, con la transcripción como texto y sin `tools`: varios proveedores responden 400 a un historial con llamadas si la petición no trae herramientas. Cada línea citada lleva `| `, para que la salida de un comando no pase por un mensaje del usuario.
- **Lo que Moss sabe no se le pregunta al modelo:** tus mensajes, los archivos cambiados, los comandos con su código y las tareas van después del resumen y dicen que ganan. Un "las pruebas pasan" inventado no tapa un `Exit code: 1`.
- A medio turno se conserva la última respuesta con sus resultados si caben en el 20 % de la ventana: sin ella, el modelo lo volvería a leer.
- Un resumen cortado por "Máx. tokens" se usa, con una nota para el modelo y un aviso.
- **Nunca en ciclo:** recién compactado y a menos de 10 puntos del umbral, el turno se detiene (`TurnEnd::ContextFull`).

## 8. Deshacer

`/deshacer` revierte los archivos del último turno (hasta 64 MiB). Compara antes de restaurar: uno que cambiaste después no se toca. El modelo se entera en el siguiente mensaje. Lo que hizo un comando no se puede deshacer, y lo dice.

## 9. La TUI

- Una columna, sin la barra del chat. De abajo hacia arriba: caja, tareas, línea de estado.
- Los comandos del modo van en `kCommands`, con su `CommandMode`. Ctrl+O es "salida completa" aquí y "foco a la barra" en el chat.
- El diff pasa por `hide_secret`. Sus colores están en `Palette` y pasan de 4.5:1 en todos los temas.
- `/init` pasa por la aprobación, como cualquier `write`.

## 10. RPC y GUI (pendiente)

Todo aditivo, sin cambiar `protocol_version`:

- Métodos: `code.open {cwd}`, `code.send`, `code.cancel`, `code.approve {call, decision: allow | allow_always | reject, reason?}`, `code.mode.set`, `code.sessions.list`.
- Eventos: `code.tool_started`, `code.tool_args_delta`, `code.tool_finished`, `code.approval_requested {call, kind, summary, diff?, command?}`, `code.todos`, `code.mode`, `code.usage`, más los de conversación que ya existen.
- GUI: una sección "Code" con el selector de carpeta, los mismos mensajes, diffs y la pregunta de aprobación como tarjeta.

## 11. Seguridad

- **Lo que el modelo lee son datos, no órdenes.** Un archivo puede traer texto escrito para engañarlo; por eso los comandos preguntan y Sin preguntar sale en rojo.
- Las keys no llegan al modelo: entorno filtrado, carpeta de Moss bloqueada y `hide_secret` sobre cada resultado.
- Un comando aprobado y sin aislar puede hacer lo que tú puedes. El aislamiento no corta la red, salvo que lo pidas.
- Los riesgos que quedan, para quien lo usa: [19-moss-code-uso.md](19-moss-code-uso.md#seguridad).

## 12. Pruebas

El ciclo se prueba con `FakeTransport` y guiones, cancelando en cada estado, también en `tsan`. Los comandos, con procesos reales en Linux. `moss code -p` corre de punta a punta contra `tools/fake-llm.py` (`check-code-e2e.py`), y `check-code-kill.py` mata a Moss con SIGKILL en cada punto del guardado.

## 13. Lo que sigue

- **C6:** RPC y GUI (sección 10).
- **C7:** comandos en Windows (PowerShell), si hace falta.

Lo demás se decide con datos: en qué falla `tools/acceptance.sh` con modelos reales.

## 14. Fuera de alcance de la primera versión

Subagentes, MCP, hooks y skills; `web_fetch` y `web_search`; imágenes, varias carpetas raíz y procesos en segundo plano; volver a cualquier mensaje anterior; el `thought_signature` de Gemini y los modelos que escriben las llamadas como texto.
