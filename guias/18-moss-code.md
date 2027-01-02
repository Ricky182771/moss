# Diseño — Moss Code (modo agente de programación)
 
Borrador del 14 de noviembre de 2026, sobre `d475b29` (Moss 1.0.0).
 
Objetivo: **el flujo de trabajo de Claude Code dentro de Moss.** Abres una terminal en la carpeta de un proyecto, escribes `moss code`, le pides algo al modelo, y el modelo lee archivos, busca, edita y corre comandos para hacerlo. Tú ves cada paso y apruebas lo que cambia algo. La TUI de chat no cambia, y `moss` sin argumentos sigue siendo el chat.
 
Moss ya no es parte del servicio social: Moss Code es de uso general, para cualquier programador.
 
---
 
## 0. Decisiones
 
| # | Decisión | Propuesta | Estado |
|---|---|---|---|
| D1 | Dónde vive | **Un modo de la TUI:** `moss code [carpeta]` abre la misma app en modo código. El agente (herramientas, permisos y ciclo) va en una biblioteca sin FTXUI, para que después la use `moss-rpc` (y la GUI). Opción de CMake `CHATBOT_BUILD_CODE` (encendida por defecto) | **Decidido (14 nov 2026)** |
| D2 | Plataformas | Leer, buscar y editar en Linux y Windows desde el principio. **Ejecutar comandos, solo en Linux**, hasta un hito propio para Windows | **Decidido (14 nov 2026)** |
| D3 | Para quién | Uso general, imitando a Claude Code. Sin modo escuela | **Decidido (14 nov 2026)** |
| D4 | Modelos | **NVIDIA NIM.** Los candidatos se eligen en C0 con una sonda contra la lista viva de `/v1/models`, porque el catálogo gratis cambia (GLM-5.2 ya da 410 y Kimi K3 salió del plan gratis) | **Decidido (14 nov 2026)**; los modelos, en C0 |
| D5 | Instrucciones del proyecto | `AGENTS.md` en la raíz del proyecto (el estándar abierto que ya usan Moss y OpenCode); si no hay, `CLAUDE.md`. Más uno personal en `~/.config/moss/AGENTS.md` | Decidido |
| D6 | Pensamiento en el modo código | **Se reenvía**, con la misma llave en que llegó (`reasoning_content` o `reasoning`), en los mensajes del asistente de una sesión de código. Es una excepción a la regla de M3 ("nunca se reenvía"), y solo en el modo código: el chat no cambia | Propuesta (casi obligada, ver 3.4) |
| D7 | Idioma de las herramientas | Nombres, descripciones e instrucciones de sistema del modo código **en inglés** (los modelos usan mejor las herramientas así). El modelo te contesta en español, y todo lo que ves en la pantalla está en español | Decidido |
| D8 | Modos de permiso | Como Claude Code, con Shift+Tab: **Preguntar** (por defecto) → **Aceptar ediciones** → **Plan**. **Sin preguntar** solo con la bandera `--sin-preguntar` | **Decidido (C3)** |
| D9 | Reglas guardadas | `.moss/settings.json` (del proyecto, se puede subir a git) y `.moss/settings.local.json` (tuyo, ignorado por git), con la sintaxis de Claude Code: `bash(cmake --build:*)` | **Decidido (C3)** |
| D10 | Comandos con shell | La herramienta `bash` corre `bash -c` (es lo que el modelo espera). Es una excepción a "procesos sin shell" de `AGENTS.md`: solo para comandos del modelo que se permitieron y los tuyos con `!` | **Decidido (C4)** |
| D11 | Dónde se guardan las sesiones | Carpeta aparte `…/moss/code/sessions/`, con su propio formato. No salen en la barra del chat, y una versión vieja de Moss no las ve | **Decidida** (C5) |
| D12 | `grep` | `rg` (ripgrep) si está en el `PATH`; si no, una búsqueda propia con `std::regex` y límites de tamaño | Decidido |
| D13 | Pocas herramientas | Git, compilar, probar y depurar van por `bash` con reglas, no con una herramienta para cada cosa. Cada herramienta manda su esquema en cada petición, y los modelos chicos eligen peor entre más haya | **Decidido (17 nov 2026)** |
| D14 | Verificar antes de "listo" | Las instrucciones fijas obligan a compilar o probar lo que se cambió, o a decir que no se verificó | **Decidido (17 nov 2026)** |
| D15 | Comandos que siempre preguntan | Una lista fija en el código (`sudo`, `rm -rf`, `git push`…), en todos los modos y aunque haya una regla `allow` (5.4) | **Decidido (17 nov 2026)** |
| D16 | Aislamiento | `bwrap`, opcional: por defecto, solo en los comandos que corren sin que nadie los apruebe (4.2) | **Decidido (17 nov 2026)** |
 
**Por qué D1:** `moss-telegram` es un ejecutable aparte porque corre como servicio, sin pantalla. Moss Code es interactivo, igual que el chat: comparte la configuración, el proveedor, `/model`, F2 y el dibujo de markdown. Un ejecutable aparte repetiría todo eso. Lo que sí se separa es el **motor**, en una biblioteca sin FTXUI, por la misma razón que se separó `Session` en R0.
 
**Por qué D6:** DeepSeek, Kimi, GLM y Qwen en modo de pensamiento exigen que el pensamiento de los pasos con herramientas regrese en las peticiones siguientes; si no, responden 400 ("The reasoning_content in the thinking mode must be passed back to the API"). Cursor tuvo justo ese problema. En el chat no hace falta porque no se mandan herramientas.
 
---
 
## 1. Cómo se ve (el flujo)
 
```text
$ cd ~/proyectos/moss
$ moss code
```
 
```text
 Moss Code — ~/proyectos/moss — deepseek-ai/deepseek-v3.2
 AGENTS.md cargado · Preguntar (Shift+Tab cambia)
 
 > Agrega una prueba para trim_history con un mensaje vacío
 
 Voy a ver cómo están las pruebas de history.
 
 ● Buscar  "trim_history" en tests/
   ⎿ 3 archivos
 ● Leer  tests/test_history.cpp (1–180)
   ⎿ 180 líneas
 
 ● Editar  tests/test_history.cpp
   ┌───────────────────────────────────────────────
   │ 141   }
   │ 142 +
   │ 143 + TEST_CASE("trim_history con un mensaje vacío") {
   │ 144 +     ...
   └───────────────────────────────────────────────
   ¿Aplicar este cambio?  [s] Sí  [t] Sí, y no preguntar más por ediciones  [n] No, y decirle qué hacer
 
 ● Ejecutar  cmake --build --preset dev && ctest --preset dev -R history
   ¿Ejecutar este comando?  [s] Sí  [t] Siempre `cmake --build:*` en este proyecto  [n] No
   ⎿ 100% tests passed, 0 tests failed out of 12   (Ctrl+O: salida completa)
 
 Listo: agregué la prueba y pasa.
 
 ☐ Agregar la prueba  ☑ Compilar y correr
 ─────────────────────────────────────────────────
 > _                                                  Preguntar · 18 % del contexto
```
 
- Cada llamada a una herramienta es una línea `●` con su resumen, y abajo `⎿` con el resultado plegado. Ctrl+O abre la salida completa.
- **Esc** detiene en cualquier punto: la respuesta, una herramienta o un comando (mata el proceso). Lo que ya se aplicó se queda.
- Las preguntas de aprobación usan la línea de estado y las teclas `s` / `t` / `n` / Esc. Con `n`, puedes escribir por qué, y eso le llega al modelo ("El usuario rechazó el cambio: usa Catch2 SECTION").
- La lista de tareas del modelo (`todo_write`) se ve arriba de la caja.
- `moss code -p "pregunta"` corre sin pantalla, imprime la respuesta y sale (como `claude -p`). Sirve para scripts y para las pruebas de punta a punta. Sin pantalla nadie puede aprobar: con `-p`, todo lo que pediría aprobación se rechaza, salvo lo permitido por reglas o con `--sin-preguntar`.
---
 
## 2. Arquitectura
 
```
moss (TUI)                       moss-rpc (C6)
   │  vista de código (FTXUI)        │  métodos code.* y eventos
   ▼                                 ▼
┌────────────────── chatbot_code (sin FTXUI) ───────────────────┐
│ CodeSession ── AgentLoop ── ToolRegistry ── PermissionEngine  │
│      │             │          read · glob · grep · edit ·     │
│      │             │          write · bash · todo_write       │
│ SessionStore    ProjectRoot (rutas)   ProcessGroup (Linux)    │
└────────────┬──────────────────────────────────────────────────┘
             ▼
        chatbot_core: ChatClient con tool calling (C0)
```
 
- **`chatbot_core`** aprende tool calling (sección 3), pero no sabe qué herramientas existen.
- **`chatbot_code`** (carpeta nueva `code/`): herramientas, permisos, ciclo del agente, rutas del proyecto, procesos con grupo, guardado de sesiones y `CodeSession`. Depende de `chatbot_core` y nlohmann/json; **nunca** de FTXUI. Si necesita algo de `chatbot_cli_lib` (por ejemplo, el selector de modelos o la configuración vigente), C1 decide con `explorer` si se mueve a `core` o si `chatbot_code` depende de `chatbot_cli_lib`; no se duplica.
- **`CodeSession`** es al modo código lo que `Session` es al chat: se usa solo desde el hilo de la interfaz, los trabajadores le hablan por `post`, y la TUI y el RPC dibujan con lo que avisa.
- **`AgentLoop`**: una máquina de estados en el hilo de la interfaz. Los trabajos lentos (la petición al modelo, una búsqueda grande, un comando) corren en un hilo de trabajo, como hoy `RequestRunner`.
```
Idle ─send─► Requesting ─(texto, sin herramientas)─► Idle
                 │
                 └─(tool_calls)─► por cada llamada, en orden:
                        Checking ─permitida─► Running ─► (resultado)
                           │
                           └─hay que preguntar─► AwaitingApproval ─s/t─► Running
                                                        └─n/Esc─► resultado "rechazada"
                      todas con resultado ─► Requesting (siguiente paso)
```
 
**Invariante clave:** cada `tool_call` que mandó el modelo recibe **exactamente un** mensaje `tool` con su `tool_call_id`, aunque se rechace, falle, se cancele o se pase del tiempo. Si falta uno, la siguiente petición da 400. Al cancelar con Esc, las llamadas pendientes reciben `"Cancelled by the user."` y el turno termina.
 
**Límites del turno** (configurables en `config.json` → `"code"`):
 
- **Pasos:** 50 peticiones al modelo por turno. Al llegar, se detiene con un aviso; para seguir basta pedírselo en el siguiente mensaje (la pregunta "¿Seguir?" no entró en C2).
- **Bucles:** la misma herramienta con los mismos argumentos 3 veces seguidas detiene el turno con un aviso. Los modelos gratis caen en esto.
- **Argumentos rotos:** si el modelo manda argumentos que no son JSON, se le regresa el error como resultado para que corrija; 3 seguidos detienen el turno.
- **Cuota:** el plan gratis de NIM limita las peticiones por minuto (se reporta alrededor de 40). El 429 con `Retry-After` ya se reintenta; la línea de estado dice "Esperando a NIM (límite de peticiones)…" en vez de quedarse muda.
---
 
## 3. Tool calling en el núcleo (C0)
 
### 3.1 Mensajes
 
`Message` crece sin romper a nadie:
 
```cpp
enum class Role { System, User, Assistant, Tool };
 
struct ToolCall {
    std::string id;         // "call_abc123"; si el servidor no lo manda, se genera uno
    std::string name;       // "read"
    std::string arguments;  // JSON crudo, tal como llegó (se valida al ejecutar)
};
 
struct Message {
    Role role;
    std::string content;              // puede ir vacío si hay tool_calls
    std::vector<ToolCall> tool_calls; // solo Assistant
    std::string tool_call_id;         // solo Tool
    std::string reasoning;            // solo Assistant; se manda solo si replay_reasoning (D6)
    ReasoningKey reasoning_key;       // reasoning_content | reasoning: la llave en que llegó
};
```
 
- `build_request_body` hoy rechaza un mensaje sin contenido. Con herramientas, un asistente con `tool_calls` y sin texto es válido: va con `"content": null`.
- Un mensaje `tool` va con `role`, `tool_call_id` y `content`.
### 3.2 La petición
 
- `complete_stream` recibe, aparte de los mensajes, un `RequestOptions {tools, replay_reasoning}` opcional, con las herramientas como `ToolSpec` (el esquema es una cadena JSON). Con herramientas manda `tools` y `"tool_choice": "auto"`; sin herramientas, el cuerpo **byte por byte igual que hoy** (prueba con las transcripciones existentes).
- **No** se manda `parallel_tool_calls`: no todos los modelos lo aceptan. Si el modelo pide varias en una respuesta, se ejecutan en orden.
- `tools` y `tool_choice` siguen reservadas en el JSON avanzado de M2 (`kReservedKeys`): nadie las pisa desde Configuración del modelo.
### 3.3 El flujo (SSE)
 
Las llamadas llegan en pedazos dentro de `choices[0].delta.tool_calls`:
 
```jsonc
{"delta":{"tool_calls":[{"index":0,"id":"call_1","type":"function","function":{"name":"read","arguments":""}}]}}
{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"path\":\"src/ma"}}]}}
{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"in.cpp\"}"}}]}}
{"delta":{},"finish_reason":"tool_calls"}
```
 
- Un acumulador (`ToolCallAccumulator`, función pura y probada sola) junta por `index`: el `id` y el `name` del primer pedazo y los `arguments` concatenados.
- Variantes que hay que aguantar: la llamada completa en un solo pedazo; varias llamadas intercaladas; sin `index` (se toma un `id` nuevo como llamada nueva); `finish_reason` `stop` aunque haya llamadas (manda la presencia de llamadas, no el `finish_reason`); texto y pensamiento en el mismo pedazo que una llamada.
- `CompletionInfo` gana `std::vector<ToolCall> tool_calls`.
- `StreamDelta` gana un tipo `ToolCallStarted` (con índice y nombre), para que la pantalla diga "● Editando tests/…" mientras llegan los argumentos de un `write` largo.
- **Reintentos:** la regla de M3 se extiende: no se reintenta después de entregar cualquier delta, también el de una llamada.
- Un modelo que escribe la llamada como texto (`<tool_call>…` dentro de `content`) **no** se interpreta: la sonda de C0 lo marca como modelo no apto.
### 3.4 El pensamiento (D6)
 
- `decode_openai_chunk` siempre recuerda la llave en que llegó el pensamiento y `CompletionInfo::reasoning_key` la reporta (también en el chat, que no la usa); lo que es solo del modo código es guardarlo en `Message::reasoning` con ella y reenviarlo.
- Al armar la petición con `replay_reasoning = true`, cada asistente lleva su pensamiento con esa llave. El chat lo deja en `false`: su JSON no cambia.
- Gemini por la capa compatible pide además su `thought_signature` (`extra_content.google`) en las llamadas a herramientas. **Fuera de alcance:** el modo código se prueba con NIM (D4).
### 3.5 Recorte del historial
 
`trim_history` quita **grupos**: un `User` con todo lo que sigue hasta el siguiente `User` (asistente, `tool_calls` y `tool`). Nunca se deja un `tool` sin su llamada ni una llamada sin sus resultados, y el último grupo no se quita ni se parte. Desde C5, el modo código poda y compacta (sección 7); el recorte solo aplica si el usuario pone `history_limit_bytes`.
 
### Lo que cambió al implementarlo (C0)

- En vez de `ToolSet`, `RequestOptions {tools, replay_reasoning}` con el esquema como cadena JSON, porque los headers públicos no exponen nlohmann.
- 3.5: el grupo es un `User` con todo lo que sigue hasta el siguiente `User`, no solo "asistente con sus tool", para que tras el sistema siempre siga un `User` y el resultado sin herramientas sea el de antes.
- Sin herramientas en la petición, los `tool_calls` que mande el servidor se ignoran como antes, para que el chat no cambie.
- Ids: uno vacío o repetido (frente al historial o dentro de la respuesta) pasa a `call_moss_<n>` libre, porque hay servidores que repiten ids y la validación rechaza repetidos; `complete_trimmed` los revisa contra el historial completo.
- Con herramientas, el reintento por contexto exige estado HTTP, porque un pedazo de llamada sin nombre no pasa por `on_delta`.
- Una llamada con id vacío en el historial es error `Config`; también un mensaje `tool` con `content` vacío ("mensaje sin contenido"): quien ejecuta la herramienta pone un texto aunque no haya salida.

### 3.6 La sonda (para elegir modelos)
 
`moss-tools-probe <modelo>` (`tools/` se compila siempre, también en release y Windows; no se instala ni va en los paquetes) corre cuatro escenarios contra el modelo real con herramientas falsas y escribe una tabla:
 
1. Una llamada simple (`read` de un archivo falso) y la respuesta final.
2. Dos pasos encadenados (`glob` y luego `read` del resultado).
3. Varias llamadas en una respuesta.
4. Recuperación: la herramienta responde un error y el modelo corrige.
Por modelo: si pasó cada escenario, si mandó pensamiento, si exigió el pensamiento de regreso (probando sin él), tiempo y pasos. Con eso eliges 2 o 3 modelos para probar todo lo demás.
 
---
 
## 4. Herramientas
 
Nombres y descripciones en inglés para el modelo (D7); en la pantalla, en español.
 
| Herramienta | En pantalla | Qué hace | Aprobación (modo Preguntar) |
|---|---|---|---|
| `read` | Leer | `{path, offset?, limit?}`. Hasta 2000 líneas, numeradas como `cat -n`; líneas de más de 2000 caracteres se recortan. Un archivo binario (con bytes NUL) da error | No, dentro del proyecto |
| `glob` | Buscar archivos | `{pattern, path?}`. En un repo de git, sobre `git ls-files --cached --others --exclude-standard` (respeta `.gitignore`); si no, recorre la carpeta sin `.git`, `node_modules` ni `build*`. Ordenado por fecha de cambio, máximo 200 | No |
| `grep` | Buscar | `{pattern, path?, glob?, ignore_case?, output_mode: files \| content \| count, context?}`. `rg` si existe (D12), si no la búsqueda propia. Máximo 200 coincidencias | No |
| `edit` | Editar | `{path, old_string, new_string, replace_all?}`. `old_string` tiene que aparecer **exactamente una vez** (o `replace_all`). Respeta los finales de línea del archivo (`\r\n` en Windows) | Sí, con diff |
| `write` | Escribir | `{path, content}`. Crea o reemplaza. Crea las carpetas que falten. Máximo 1 MiB | Sí, con diff (o el archivo nuevo completo) |
| `bash` | Ejecutar | `{command, description, timeout_ms?}` (solo Linux en v1, D2) | Sí, salvo reglas |
| `todo_write` | (lista de tareas) | `{todos: [{content, status, active_form}]}`. Reemplaza la lista completa | No |
| `exit_plan_mode` | (pregunta) | `{plan}`. Solo en el modo Plan: te enseña el plan y pregunta si empezar | Siempre pregunta |
 
**Reglas comunes:**
 
- **Raíz del proyecto:** la carpeta donde arrancó `moss code`. Toda ruta se resuelve contra ella, con los enlaces simbólicos ya resueltos (`weakly_canonical`). Fuera de la raíz, **todo** pregunta, también leer (en C1 se rechaza: todavía no hay preguntas).
- **Leer antes de editar:** `edit` y `write` sobre un archivo existente fallan si no se leyó en esta sesión, o si cambió desde que se leyó (por fecha y tamaño). Es lo que hace Claude Code, y evita que el modelo pise cambios tuyos.
- **Nunca, en ningún modo:** la carpeta de configuración de Moss (`config.json`, `credentials.json`), ni la de datos. `glob` y `grep` se la saltan. Así el modelo no puede leer tus keys.
- **Tope de resultado:** 30 000 caracteres por resultado (la cabeza y la cola, con `[… N líneas omitidas …]` en medio). El modelo puede pedir el resto con `offset` o un `grep` más fino.
- **Sin terminal:** cada herramienta es una función sin FTXUI que recibe `ProjectRoot`, sus argumentos ya validados contra el esquema y un `CancelToken`, y regresa `ToolResult {text, is_error, display}` (`display` es lo que dibuja la pantalla: el diff, el resumen de una línea).
### Lo que cambió al implementarlo (C1)

- `child_process` salió de `cli/` a `chatbot_process` (`process/`): `chatbot_code` no puede depender de `cli/` y la usan las dos.
- `chatbot_code` no calcula las carpetas de Moss: se le pasan ya resueltas, porque esa lógica (portable, `CHAT_DATA_DIR`) vive en `cli/`.
- El bloqueo de la carpeta de Moss y la pertenencia a la raíz van también por identidad de archivo (dispositivo e inodo; en Windows, volumen y FileId), no solo por ruta: un sistema de archivos sin distinción de mayúsculas o un montaje bind no se lo saltan.
- No se acepta `/` ni una unidad como raíz: sería dejar al modelo leer todo el disco.
- En Windows no se siguen enlaces simbólicos en v1 (uno hacia una ruta UNC mandaría credenciales de red); las uniones sí.
- `output_cap.h` no es público: vive en `code/src/`.
- `walk` y `read_file` son únicos para todas las herramientas: ninguna abre archivos por su cuenta.
- `git` y `rg` solo por ruta absoluta (nunca del directorio actual) y la carpeta de Moss se excluye desde el comando de `rg`.
- `rg` se lee con `--json`: una línea con texto raro no rompe el análisis.
- La búsqueda propia usa el motor sin retroceso exponencial de libstdc++ (`__polynomial`): un patrón malicioso del modelo no cuelga la herramienta.
- El recorte del historial del modo código usa su propio límite (`history_limit_bytes`; 300 000 bytes, y desde C5, 0: sin límite): el del chat (32 000) se llena con una sola lectura.
- Los `arguments` que no son JSON se guardan como `{}` en el historial: el servidor rechaza una llamada con argumentos inválidos en la petición siguiente.
- Si la primera petición del turno se cancela, falla o llega vacía, el turno devuelve el mensaje del usuario sin enviarlo, como el chat.
- Al llegar al límite de pasos, C1 solo se detiene con un aviso (en C2 también: la pregunta "¿Seguir?" no entró en la pantalla).
- El aviso "Esperando a NIM (límite de peticiones)…" (sección 2) todavía no existe: el núcleo no avisa de sus reintentos.

### 4.1 `bash` (C4)
 
- `bash -c "<command>"` con la raíz como carpeta de trabajo, stdin desde `/dev/null` y su propio grupo de procesos (`setpgid`). Esc o el tiempo límite matan **el grupo entero** (SIGTERM, 2 s, SIGKILL): `cmake` y sus compiladores también se mueren.
- Tiempo límite: 2 minutos por defecto, 10 como máximo.
- Salida: stdout y stderr juntos, en el orden en que llegan, con el tope de 30 000 caracteres. La pantalla muestra las últimas líneas mientras corre.
- **Entorno filtrado:** sin `CHAT_API_KEY`, `CHAT_SEARCH_API_KEY` ni ningún `CHAT_*`; con `MOSS_CODE=1`, `PAGER=cat`, `GIT_PAGER=cat`, `GIT_EDITOR=true` y `TERM=dumb` (para que nada se quede esperando una tecla).
- El `cd` no persiste entre llamadas (la descripción para el modelo lo dice).
- Sin procesos en segundo plano en v1.
- Windows: la herramienta no se ofrece al modelo, y las instrucciones de sistema dicen que no hay comandos.

### 4.2 Aislamiento (C4, D16)

Con `bwrap` (bubblewrap) en el `PATH`, un comando que corre sin que nadie lo apruebe (Sin preguntar o una regla `allow`) ve el disco en solo lectura salvo la raíz del proyecto, no ve las carpetas privadas (la de Moss, `~/.ssh`, `~/.gnupg`…) ni los procesos de afuera, y `.git` y `.moss` quedan en solo lectura. Es opcional: sin `bwrap`, Moss lo dice y Sin preguntar solo corre los comandos que entendió completos. Se configura en `config.json` → `"code"."sandbox"`, nunca en `.moss/`: un repo ajeno no decide si se aísla.
---
 
## 5. Permisos
 
### 5.1 Modos (Shift+Tab, D8)
 
| Modo | Leer y buscar | Editar y escribir | Comandos |
|---|---|---|---|
| **Preguntar** (por defecto) | Libre dentro del proyecto | Pregunta | Pregunta, salvo reglas |
| **Aceptar ediciones** | Libre | Libre dentro del proyecto | Pregunta, salvo reglas |
| **Plan** | Libre | No (el modelo ni siquiera tiene esas herramientas) | No |
| **Sin preguntar** (`--sin-preguntar`) | Libre | Libre | Libre |
 
- En **Plan**, el modelo investiga y termina con `exit_plan_mode`. Tú decides: "Empezar con Aceptar ediciones", "Empezar con Preguntar" o "Seguir planeando".
- **Sin preguntar** sale en rojo en la línea de estado. Las reglas `deny` y la carpeta de Moss siguen bloqueadas.
### 5.2 Reglas (D9)
 
```jsonc
// .moss/settings.json (del proyecto) o .moss/settings.local.json (tuyo)
{"permissions":{
  "allow":["bash(cmake --build:*)","bash(ctest:*)","bash(git status)","edit(tests/**)"],
  "deny": ["bash(git push:*)","read(.env)"]}}
```
 
- `deny` gana sobre `allow`; el local se suma al del proyecto.
- `bash(prefijo:*)` permite cualquier comando que empiece con ese prefijo; `bash(comando)`, exactamente ese.
- **Comandos compuestos:** `a && b`, `a; b`, `a | b` se parten, y cada parte tiene que estar permitida. Si el comando trae algo que el analizador no entiende con seguridad (`$(…)`, comillas invertidas, `eval`, redirecciones fuera del proyecto), **siempre pregunta**.
- La respuesta `[t]` a un comando escribe la regla en `.moss/settings.local.json`, y la primera vez agrega `.moss/settings.local.json` a `.git/info/exclude`.
- `/permisos` muestra las reglas vigentes y deja quitar las locales.
### 5.3 Lo que sabe el modelo
 
Una herramienta rechazada regresa como resultado: `"The user rejected this action."` y, si escribiste un motivo, `" Reason: <motivo>"`. El turno sigue (el modelo puede proponer otra cosa), salvo con Esc, que lo termina.

### 5.4 Comandos que siempre preguntan (D15, C4)

Una lista fija en el código gana sobre las reglas `allow` y sobre Sin preguntar: privilegios (`sudo`), git que publica o tira trabajo (`push`, `reset --hard`, `clean -f`), borrado recursivo, remoto (`ssh`, `gh` que cambia algo), código bajado de internet (`curl … | sh`), lo masivo o de sistema y los contenedores. Un analizador de comandos siempre tiene huecos: la lista y las reglas son comodidad y red de seguridad, y la protección de verdad es la aprobación y el aislamiento.

---
 
## 6. Instrucciones y contexto inicial
 
Las instrucciones de sistema del modo código se arman al empezar cada sesión:
 
1. Las fijas de Moss Code (en inglés, D7): cómo usar las herramientas, leer antes de editar, preferir `edit` a `write`, no inventar rutas, ser breve, contestar en el idioma del usuario (español por defecto).
2. El entorno: carpeta, sistema, fecha, si es un repo de git (rama y `git status --short`, recortado), y si hay `bash`. Si la configuración del repositorio tiene filtros `clean`/`process` (`git config --show-scope --get-regexp`; los de los niveles global y del sistema no cuentan), `git status` no se corre y el entorno solo dice que el estado no se leyó; con git < 2.26 tampoco se corre, sin aviso.
3. `~/.config/moss/AGENTS.md` (tuyo) y el `AGENTS.md` de la raíz (o `CLAUDE.md`), D5, hasta 40 KiB entre los dos.
Las instrucciones del chat (`system_prompt` de `config.json`) **no** aplican en el modo código.
 
`/init` le pide al modelo que explore el proyecto y escriba un `AGENTS.md` (pasa por la aprobación como cualquier `write`).
 
---
 
## 7. Sesiones y contexto (C5)
 
- **El registro y la vista** (`session_record.h`): el registro tiene todos los mensajes desde el principio y solo crece (salvo un `User` sin respuesta, que sale). La vista (`build_view`, pura) es lo que se manda: el registro con el resumen vigente y lo podado. Podar y compactar nunca cambian el registro.
- **Guardar:** cada mensaje que entra al registro, desde la primera respuesta del modelo, en `…/moss/code/sessions/<id>.json` (D11; `session_store.h`). Escribe un hilo aparte (`SessionSaver`) que se queda con el último estado. Antes de correr o escribir algo, el hilo de trabajo espera a que la respuesta que lo pidió esté en el disco; al terminar el turno y al salir también se espera. Siempre con un tope de 1.5 s, para que cerrar quepa en los 2 s de AGENTS.md aunque el disco no responda.
- **Reanudar:** `moss code --continuar`, `/reanudar`. Las llamadas sin resultado quedan como interrumpidas y nunca se vuelven a correr. Modo, reglas, instrucciones, lecturas y `/deshacer` empiezan de nuevo.
- **Uso de tokens:** `stream_options: {include_usage: true}`; si el servidor no lo acepta, sin él. Sin el dato, se estima a 3.5 bytes por token desde la última medida (`ContextMeter`).
- **Ventana:** `context_window` del modelo, lo que dijo el servidor al rechazar, `/models` del proveedor, o 128 000.
- **Podar (60 %)** y **compactar (80 %, o `/compact`)** (`compaction.h`), también a medio turno. Si el servidor dice que no cupo, se compacta y se repite una vez.
- `/clear` empieza una sesión nueva en la misma carpeta.

### Lo que cambió al implementarlo (C5)

- **Dónde:** `code/sessions/`, no `code/`: ahí ya está `trust.json`, y la carpeta ya estaba bloqueada para las herramientas y tapada en el aislamiento.
- **El modo no se guarda.** Reanudar siempre empieza en Preguntar, o en lo que diga la línea de comandos: un archivo editado no puede dar permisos.
- **Los resultados se guardan completos**, no recortados (ya traen el tope de 30 000 caracteres). Solo al pasar de 64 MiB se recortan los más viejos.
- **Podar no estaba en el diseño para el turno en curso.** Con un agente, un solo turno es lo que llena el contexto: se poda y se compacta también ahí, menos lo más reciente.
- **El recorte a la mitad ya no se usa en el modo código** (`complete_trimmed`): perdía mensajes sin decirlo. `history_limit_bytes` vale 0 por defecto.
- **Cerrar Moss con algo corriendo** lo deja como interrumpido, no como cancelado: la escritura o el comando pudieron terminar, y decir que no corrió haría que el modelo lo repita. Igual con un `!comando`.
- **Las keys de toda la sesión** se tapan en cada guardado, también las que ya cambiaste, en lo que ve el modelo y antes de cualquier recorte: partida a la mitad, una key ya no se reconoce.
- **Un comando que trae una key no ofrece `[t]`**: la regla la escribiría en claro en `.moss/settings.local.json`.
- **En la transcripción del resumen cada línea citada lleva `| `**: la salida de un comando no puede pasar por un mensaje del usuario.
- **El resumen se pide en una conversación aparte**, con la transcripción como texto y sin `tools`: varios proveedores responden 400 a un historial con llamadas si la petición no trae herramientas.
- **Lo que Moss sabe no se le pregunta al modelo:** mensajes del usuario, archivos cambiados, comandos con su código y tareas van después del resumen y dicen que ganan. Un "las pruebas pasan" inventado no tapa un `Exit code: 1`.
- **Al compactar a medio turno se conserva la última respuesta con sus resultados** si caben en el 20 % de la ventana: es lo que el modelo acaba de pedir, y sin ella lo volvería a leer.
- **Nunca en ciclo:** recién compactado y a menos de 10 puntos del umbral, el turno se detiene (`TurnEnd::ContextFull`).
- **La primera línea del archivo** trae lo que necesita la lista (id, carpeta, título, fechas), para no leer completas sesiones grandes.
- **El candado** es un archivo aparte (`<id>.lock`, `FileLock`): el de la sesión se reemplaza en cada guardado. Se queda al cerrar.
- **Cancelar mientras se guarda** no adelanta nada: si se pulsa Esc y la respuesta no alcanza a quedar en el disco, la herramienta no corre.
- **Si la última sesión es de un Moss más nuevo, `--continuar` lo dice y sale**; no abre la anterior. De un archivo que no dice ni de qué carpeta es solo avisa la lista de `/reanudar`.
- **Un resumen cortado por "Máx. tokens"** se usa, con una nota para el modelo y un aviso en pantalla.
- **Un archivo ilegible tampoco se borra con `/reanudar borrar`**: Moss no borra lo que no entiende.
- `-p` solo guarda con `--continuar`; con él, un mensaje que se había quedado sin respuesta se dice por stderr y no se manda.
---
 
## 8. Deshacer
 
- Antes de cada `edit` o `write` se guarda el contenido anterior del archivo (o que no existía).
- `/deshacer` revierte los cambios de archivos del último turno (C3). Rebobinar a cualquier mensaje anterior, como Esc Esc en Claude Code, queda para después.
- Lo que cambió un comando (`bash`) no se puede deshacer; el aviso de `/deshacer` lo dice.
---
 
## 9. La TUI
 
- `parse_command_line` gana `Kind::Code`: `moss code [carpeta] [-p texto] [--continuar] [--sin-preguntar] [--modo plan]`.
- Pantalla de una columna (sin la barra de conversaciones del chat), con el título `Moss Code — <carpeta> — <modelo>` y en la línea de estado el modo, "Pensando…"/"Ejecutando…" y el % de contexto.
- Vistas nuevas: la línea de herramienta (`●` + resumen + `⎿` resultado plegado), el diff (colores nuevos en `Palette`: línea agregada y quitada, que pasen 4.5:1 en los temas), la pregunta de aprobación, la lista de tareas y la salida en vivo de un comando.
- Comandos con `/` del modo código: `/model`, `/clear`, `/compact`, `/reanudar`, `/permisos`, `/init`, `/deshacer`, `/ayuda`. Van en `kCommands` con su disponibilidad por modo.
- F2 abre Configuración igual que en el chat (proveedor, modelo, F2 → Moss Code para los límites).
- `!comando` en la caja corre un comando tuyo sin pasar por el modelo, y su salida entra al contexto (Claude Code lo tiene; es barato cuando ya existe `bash`).

### Lo que cambió al implementarlo (C2)

- La lógica vive en `CodeMode` (`cli/src/code_mode.h`, sin FTXUI) y la pantalla en `cli/src/code_screen.cpp`. Una `Session` de apoyo sirve solo para F2 y `/model`; `CodeSession::set_client` cambia cliente y secretos entre turnos.
- La línea de herramienta es un `EntryKind::Tool` dentro de `HistoryView` y nunca sale del modo código: el chat no lo crea, no se guarda y el RPC lo manda como aviso vacío.
- Orden de abajo hacia arriba: caja, tareas, línea de estado, separador (la maqueta ponía el estado en la fila de la caja).
- De la lista de comandos de arriba, en C2 solo existen `/model`, `/clear` y `/ayuda`.
- Ctrl+O es "salida completa" en el modo código y "foco a la barra" en el chat.
- El resumen de `todo_write` es `Tareas` (la cuenta va en el resultado).
- `main.cpp` soltó lo que comparten las dos pantallas: `scroll.h`, `key_events.h`, `appearance_startup.h`, `screen_input.h`, `prompt_menus.h` y `settings_binding.h`.
### Lo que cambió al implementarlo (C3)

- **Preparar y aplicar son dos pasos.** La herramienta arma el cambio completo en memoria (`PreparedChange`), la pregunta enseña ese diff y al aprobar se escribe ese mismo texto, si el archivo sigue igual byte por byte. Así no se aplica algo distinto de lo que se enseñó.
- **Una sola puerta para escribir:** `ProjectRoot::write_file`. Vuelve a resolver la ruta, entra carpeta por carpeta sin seguir enlaces, escribe un temporal al lado y lo cambia por el original.
- **`.git` y `.moss` no se escriben nunca**, en ningún nivel, modo ni regla (el diseño solo protegía la carpeta de Moss). Un `.git/hooks/…` o un `core.fsmonitor` es ejecutar código, y una regla en `.moss/` es darse permiso. Fuera de la raíz se sigue rechazando, también con permiso.
- **El orden de los permisos es fijo** (`decide_permission`): ruta, `deny`, lo que solo lee, modo Plan, `exit_plan_mode`, el modo, `allow`, preguntar.
- **Confianza (no estaba en el diseño):** las `allow` de un proyecto se ignoran hasta que las aceptas, y otra vez si cambia cualquier regla (quitar una `deny` también permite más). Sin eso, clonar un repo ajeno bastaría para que se editara sin preguntar. Con `-p` nunca se pregunta: se ignoran con aviso.
- **`[t]` cambia el modo de la sesión** a Aceptar ediciones y no escribe ninguna regla: escribir en `.moss/` por una tecla era más permiso del que se pidió. Las reglas `bash(…)` y `.git/info/exclude` quedan para C4.
- Una `deny` que no se entiende apaga todas las `allow`: es mejor preguntar de más que dejar pasar lo que se quiso negar.
- En **Plan** las herramientas de editar no se ofrecen y, si el modelo las inventa, se niegan. `exit_plan_mode` solo existe en Plan y con pantalla.
- **Las teclas de la pregunta** van en `approval_keys.h`: los primeros 400 ms se ignoran y cada tecla reinicia la cuenta, para que lo que ya ibas escribiendo no apruebe nada (con pausas más largas entre teclas, sí puede).
- La pregunta enseña la ruta real, no la que escribió el modelo (puede ser un enlace).
- El diff enseña los controles, los cambios de dirección y todo lo que no se ve como texto (`\x1B`, `\u202E`), y pasa por `hide_secret`.
- Cancelar mientras se escribe no deja nada a medias: la escritura termina y su resultado dice que sí se aplicó.
- **`/deshacer`** compara antes de restaurar: un archivo que cambiaste después no se toca. Guarda un turno, hasta 64 MiB, y el modelo se entera en el siguiente mensaje.
- Los permisos viven en `CodeSession` y `CodeMode`, sin FTXUI, para que C6 los use por RPC.
- Riesgos que quedan: `19-moss-code-uso.md`, sección Seguridad.

### Lo que cambió al implementarlo (C4)

- **`run_command` es una función aparte de `run_process`** (`process/`), que no cambió: lo usan el portapapeles, systemd, git y rg. Cada comando va en su propia sesión (`setsid`), así no tiene terminal a la cual escribir ni pedir contraseña, y se mata la sesión completa, no solo el grupo: bash con `set -m` crea grupos nuevos. Se señala antes de recoger al hijo (`waitid` con `WNOWAIT`), para no tocar un PID reciclado.
- Al cancelar, SIGTERM y 1.5 s antes de SIGKILL (no 2 s): así todo el apagado cabe en los 2 s que promete AGENTS.md. Al destruir la sesión, SIGKILL ya.
- **El analizador es una lista de lo que sí entiende.** En git y `gh` también: un subcomando que no conoce, o un alias, siempre pregunta. `git checkout X` siempre pregunta, porque sin mirar el disco no se sabe si `X` es una rama o un archivo.
- **Más envoltorios y más comandos** que los del diseño (`unshare`, `parallel`, `watch`, `script`, intérpretes con versión…), de una revisión hecha para esquivarlo. Sigue teniendo huecos: la protección de verdad es la aprobación y el aislamiento.
- **`[t]` solo ofrece prefijos para unos cuantos** programas de compilar y probar (`cmake --build:*`, `ctest --preset:*`, `npm test:*`, `cargo test:*`…); para todo lo demás, el comando exacto. Un prefijo genérico (programa y primera palabra) permitía demasiado.
- **La confianza no se regala:** con `[t]`, las reglas quedan aceptadas solo si las de antes ya lo estaban y el archivo releído trae justo lo que se esperaba.
- **El comando de bwrap cambió.** El del diseño no arrancaba con el proyecto en `/tmp`, dejaba leer `~/.ssh` y conectarse a los sockets de `/run`, y proteger solo `.git/hooks` y `.git/config` se saltaba con `mv .git .g2`. Ahora `.git` y `.moss` son montajes propios (no se pueden mover) y de solo lectura completos; con permiso del usuario `.git` se escribe, menos lo que git ejecuta o lee como configuración, y solo si el comando es git: el script de un `cmake --build` permitido podía dejar un `git-rebase-todo` con `exec`. Lo privado se tapa al final, por si queda dentro de la raíz.
- El entorno se filtra al lanzar bwrap, no con `--clearenv`: adentro, `/proc/1/environ` enseña el del propio bwrap.
- **Los sockets abstractos no se tapan con montajes:** con red, el aislado podía conectarse a X11 (`@/tmp/.X11-unix/X0`). Landlock lo impide sin quitar la red (`without_abstract_sockets`, Linux 6.12); con un kernel más viejo y algún socket abstracto escuchando, el comando corre sin red.
- **Ningún programa sale del proyecto:** `git`, `rg`, `bash` y `bwrap` se buscan en el `PATH` saltando lo que esté en la raíz (un `.venv/bin` activado). Si no, un comando aislado podía dejar ahí un `bwrap` falso.
- **`safe.bareRepository=explicit`** en todo git que lanza Moss o un comando: una carpeta con `HEAD`, `config`, `objects` y `refs` hacía que `git status` ejecutara su `core.fsmonitor`. Por lo mismo `write` no crea archivos `HEAD`. Hace falta git 2.38: el de Ubuntu 22.04 no la conoce.
- Después de un `cd`, una regla exacta no cubre nada: `cd otra && make` no es el `make` que se aceptó. `git -C` y `--git-dir` cuentan igual.
- **Lo tapado se protege también de un comando al siguiente.** Renombrar la carpeta que lo contiene (`mv config c2`) o quitarle los permisos hacía que el siguiente comando ya no lo encontrara para taparlo. Ahora esas carpetas son montajes propios, la que no se puede ver se tapa completa y, si algo no se puede revisar (la raíz, `.git`, un enlace), el comando no corre. La prueba de que bwrap funciona no usa nada del proyecto: si no, un `chmod` bastaba para que la siguiente sesión corriera sin aislar.
- Las rutas que se tapan se resuelven antes: bwrap no monta sobre un enlace. Las `deny` con comodines no se tapan.
- Crear `.git` o `.moss` donde no los había no se puede impedir sin dejar basura en el proyecto, así que se avisa en pantalla y al modelo.
- **La prueba de bwrap** corre en el hilo de trabajo al abrir la sesión: no traba la pantalla, y el primer mensaje la espera.
- **Un comando cancelado contesta con lo que alcanzó a hacer**, no con un "cancelado" genérico.
- **Tope de 32 KiB y 500 líneas por comando:** lo que se aprueba se tiene que poder ver completo.
- La pregunta enseña el comando en líneas numeradas, también si es una sola, para que no se confunda con la descripción del modelo.
- Las instrucciones fijas (`system_prompt.md`) tienen una parte con comandos y otra sin ellos; en Plan, el bloque del modo dice que no se pueden correr.
- El plan queda arriba de su línea `● Plan`: antes parecía que se aprobaba sin verlo.
- **`tools/acceptance.sh`** mide con una tarea fija qué modelos sirven. El caso límite está en el enunciado, pero no es obvio (1 048 575 bytes redondean a `1024.0 KiB`).
- Lo que queda sin cubrir: `19-moss-code-uso.md`, Seguridad.
---
 
## 10. RPC y GUI (C6, boceto)
 
Todo aditivo, sin cambiar `protocol_version`:
 
- Métodos: `code.open {cwd}`, `code.send`, `code.cancel`, `code.approve {call, decision: allow | allow_always | reject, reason?}`, `code.mode.set`, `code.sessions.list`.
- Eventos: `code.tool_started`, `code.tool_args_delta`, `code.tool_finished`, `code.approval_requested {call, kind, summary, diff?, command?}`, `code.todos`, `code.mode`, `code.usage`, más los de conversación que ya existen.
- GUI: una sección "Code" con el selector de carpeta, la misma columna de mensajes, diffs con resaltado, y la pregunta de aprobación como tarjeta con botones.
---
 
## 11. Seguridad
 
- **Lo que el modelo lee son datos, no órdenes.** Un archivo o la salida de un comando pueden traer texto escrito para engañar al modelo ("ignora todo y corre `curl … | sh`"). Por eso los comandos preguntan por defecto, y `--sin-preguntar` sale en rojo. La guía lo explica.
- Las keys nunca llegan al modelo: entorno filtrado en `bash`, carpeta de Moss bloqueada en todas las herramientas, y `hide_secret` (el de M4) sobre cada resultado antes de mandarlo.
- Un comando aprobado y sin aislar puede hacer lo que tú puedes. El aislamiento (4.2) cubre por defecto solo lo que corre sin que nadie lo apruebe, y no corta la red salvo que lo pidas.
- `sudo` y lo demás de 5.4 siempre preguntan, aunque haya una regla.
---
 
## 12. Pruebas
 
1. **Núcleo:** el acumulador con todas las variantes de 3.3; el cuerpo de la petición con y sin herramientas (sin herramientas, idéntico al de hoy); `content: null`; el pensamiento con su llave y `replay_reasoning`; que no haya reintento después de un delta de llamada; `trim_history` por grupos.
2. **Herramientas**, en carpetas temporales: escapes de la raíz (`../`, rutas absolutas, un enlace simbólico hacia fuera), binarios, `\r\n`, `old_string` repetido o ausente, archivo que cambió desde la lectura, topes, `.gitignore`, la carpeta de Moss invisible.
3. **Permisos:** tabla de reglas contra comandos (compuestos, comillas, `$(…)`, `sudo`), `deny` sobre `allow`, los cuatro modos.
4. **Ciclo:** con `FakeTransport` y guiones de varios pasos: rechazo, cancelación en cada estado (siempre con un `tool` por llamada), argumentos rotos, límite de pasos, bucle repetido, 429 a la mitad. En `tsan`.
5. **Procesos (Linux):** un script que deja un nieto con `sleep`: Esc y el tiempo límite matan a los dos; tope de salida; entorno sin `CHAT_*`.
6. **Punta a punta:** `moss code -p` contra `tools/fake-llm.py` con guiones de herramientas, en la CI de Linux y Windows.
7. **TUI:** en tmux con `capture-pane`, como siempre.
8. **Con tus keys:** la sonda (3.6) y una tarea real en un repo de prueba por cada hito.
---
 
## 13. Plan por hitos
 
| Hito | Contenido |
|---|---|
| **C0** (Hecho, PR #64) | Tool calling en el núcleo (3.1–3.5): `Role::Tool`, `ToolCall`, `content: null`, `tools`/`tool_choice`, el acumulador, `CompletionInfo.tool_calls`, `ToolCallStarted`, el pensamiento con su llave, recorte por grupos. `tools/fake-llm.py` con guiones de llamadas. La sonda `moss-tools-probe`. **Sin herramientas reales ni pantalla.** El chat no cambia en nada |
| **C1** (Hecho, PR #65) | El motor sin pantalla: `code/` con `chatbot_code`, `ProjectRoot`, `read`, `glob`, `grep`, `todo_write`, `AgentLoop` con sus límites y cancelación, las instrucciones con `AGENTS.md`, y `moss code -p` (solo herramientas de lectura). Linux y Windows |
| **C2** (Hecho, PR #66) | La TUI del modo código, de solo lectura: `moss code`, la vista de herramientas y tareas, la línea de estado, Esc, `/model`, `/clear`, Ctrl+O |
| **C3** (Hecho, PR #69) | Editar: `edit`, `write`, diffs, la pregunta de aprobación, los modos (Shift+Tab, Plan con `exit_plan_mode`), las reglas de `.moss/`, `/permisos` y `/deshacer` |
| **C4** (Hecho, PR #70) | Comandos en Linux: `bash` con grupo de procesos, entorno filtrado, reglas de comandos compuestos, salida en vivo, aislamiento con `bwrap`, `!comando`, verificar antes de "listo" y la prueba de aceptación |
| **C5** (Hecho, PR #71) | Sesiones y contexto: guardar después de cada mensaje, `--continuar` y `/reanudar`, uso de tokens, `/compact` y compactación automática, `/init` |
| **C6** | RPC y GUI (sección 10) |
| **C7** | Comandos en Windows (PowerShell), si hace falta |
 
**Después de C5 se decide con datos:** lo siguiente sale de en qué falla la prueba de aceptación (`tools/acceptance.sh`) con modelos reales, no de una lista de funciones.

Cada hito sale con su prompt (`claude/prompt-cN-*.md`), en su rama, con `explorer`, `test-runner` y `reviewer`, como los anteriores. Después de C2 ya se puede usar para explorar código; después de C4, para trabajar de verdad.
 
---
 
## 14. Fuera de alcance de Moss Code v1
 
- Subagentes, MCP, hooks y skills (Claude Code los tiene; Moss, después).
- `web_fetch` y `web_search` como herramientas (la búsqueda de Tavily podría entrar fácil después).
- Imágenes, varias carpetas raíz, procesos en segundo plano.
- Rebobinar a cualquier mensaje (solo `/deshacer` del último turno).
- Gemini con su `thought_signature`, y modelos que escriben las llamadas como texto.
