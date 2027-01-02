# Guía: 7. Configuración
> Las reglas resumidas están en [AGENTS.md](../AGENTS.md). Para quien usa Moss: [configurar.md](configurar.md).

Las reglas exactas: qué se acepta, qué pasa si algo viene mal y por qué.

## 7. Configuración

Precedencia: **variables de entorno > archivo de configuración > valores por defecto.**

| Dato | Variable | Archivo | Por defecto |
|------|----------|---------|-------------|
| Proveedor (id de la tabla o `custom:<id>`) | — | `provider` | ninguno |
| Endpoints personalizados | — | `endpoints` | ninguno |
| API key | `CHAT_API_KEY` | **nunca en `config.json`**; en `credentials.json`, por proveedor | ninguno (error `Config`, salvo en host local) |
| URL base | `CHAT_BASE_URL` | `base_url` (con un endpoint, la suya) | `https://integrate.api.nvidia.com/v1` |
| Modelo | `CHAT_MODEL` | `model` | **ninguno** (error `Config`) |
| Timeout (s): total en `complete`, por inactividad en `complete_stream` | `CHAT_TIMEOUT` | `timeout_seconds` | 120 |
| Límite del historial que se envía, en bytes UTF-8 de los `content`; `0` = sin límite | `CHAT_HISTORY_LIMIT` | `history_limit` | 32000 |
| Instrucciones de sistema (`""` = sin mensaje de sistema) | — | `system_prompt` | `kDefaultSystemPrompt` |
| Ajustes por proveedor y modelo | — | `models` | ninguno: no se manda nada |
| Apariencia de la TUI | — | `appearance` | ver abajo |
| Ajustes de la GUI (Moss no los interpreta) | — | `gui` | ninguno |
| Moss Code | — | `code` | ver abajo |
| Key de búsqueda (Tavily) | `CHAT_SEARCH_API_KEY` | `credentials.json`, llave `search:tavily` | ninguno |
| Volcado de respuestas | `CHAT_DEBUG_SSE` | **nunca** | sin volcado |
| Registro de teclas | `CHAT_DEBUG_KEYS` | **nunca** | sin registro |
| Carpeta de conversaciones | `CHAT_DATA_DIR` | **nunca** | `$XDG_DATA_HOME/moss/conversations` (solo ruta absoluta) o `~/.local/share/moss/conversations`. Windows: `%LOCALAPPDATA%\moss\conversations` |
| Carpeta de `/guardar` y `/exportar` (se le agrega `moss/`) | `CHAT_DOWNLOAD_DIR` | **nunca** | ver [uso.md](uso.md#copiar-guardar-y-exportar) |

**Sin modelo por defecto, a propósito:** los proveedores los retiran, y un nombre fijo en el código acabaría roto.

### Dónde están los archivos

- `$XDG_CONFIG_HOME/moss/` o `~/.config/moss/`; en Windows, `%APPDATA%\moss\`. Que `config.json` no exista no es un error.
- Windows ignora `HOME` y `XDG_*`: MSYS2 define `HOME` y la configuración quedaría partida según la shell.
- Los resolvedores (`build_config_path`, `resolve_data_dir` y sus pares de Windows) son funciones puras que reciben los valores: las reglas de Windows también se prueban en Linux.

### Modo portable

Con un archivo `moss.portable` junto al ejecutable (no se lee, puede estar vacío), `config.json` y `credentials.json` van a `datos/` y las conversaciones a `datos/conversations/`. Las descargas no cambian. Gana sobre `XDG_*`, `HOME`, `APPDATA` y `LOCALAPPDATA`, no sobre `CHAT_*`.

El marcador se revisa una vez por proceso. Al arrancar, `prepare_portable_data_dir` crea `datos/` (0700) y prueba que se pueda escribir; si falla, error `Config` antes de abrir la pantalla. **Nunca** se cae en silencio a la carpeta del usuario: confundiría a quien cree estar en modo portable.

### Errores de arranque con doble clic

Si `main` sale con error y la consola se va a cerrar (`console_closes_on_exit`), escribe `Presiona Enter para cerrar esta ventana.` y espera con `std::cin.get()`, no `getline`: sin `ENABLE_PROCESSED_INPUT`, Enter no llega como `"\r\n"`.

### `credentials.json`

```json
{ "version": 1, "keys": { "nvidia": "...", "custom:omniroute": "...", "search:tavily": "..." } }
```

- Un archivo aparte, nunca `config.json`: la key queda fuera de lo que se comparte o versiona.
- Carpeta 0700 y archivo 0600, con escritura atómica. Si el grupo u otros tienen algún permiso, no se lee y da error `Config` ("corre chmod 600 <ruta>").
- En Windows no se revisan permisos: `stat` de MinGW reporta bits de grupo y otros, y el archivo siempre saldría abierto. Lo protege la ACL del perfil.
- Al guardar se revisa la forma (`plausible_key`), para no guardar un nombre de variable ni una key cortada.
- Las llaves de `keys` que Moss no conoce se conservan, y Moss Code tapa todas las del archivo.

### `config.json`

Todos los escritores conservan las llaves ajenas y su orden, y escriben de forma atómica. Ninguno escribe la key.

### Endpoints personalizados

`"endpoints": [{"id", "name", "base_url"}, …]`: un arreglo, para conservar el orden de la pantalla; 20 como máximo. El proveedor es `custom:<id>` en `config.json`, en `credentials.json` y en el RPC.

- `id`: `[a-z0-9][a-z0-9-]{0,31}`, único y distinto de los de la tabla y de `custom`. Sale del nombre al crearlo (`make_endpoint_id`) y **no cambia nunca**: por eso cambiar el nombre o la URL no pierde la key.
- `name`: de 1 a 40 puntos de código, sin controles y único sin distinguir mayúsculas.
- `base_url`: `validate_base_url`. Con `CHAT_BASE_URL` definida no se edita ni se puede agregar un endpoint: quedaría sin URL propia.
- **Al cargar,** una entrada inválida o de más se descarta con un aviso y las demás sirven. Al guardar, las descartadas ya no se escriben.
- **Un proveedor que no existe** (también el `"custom"` viejo, sin migración) deja `Config::provider_error`: la TUI abre F2 con ese texto y `moss-rpc` lo da como `problem`. La `base_url` de primer nivel no se usa. Pedir la lista de modelos de otro proveedor sí funciona: `ProviderSettings::request_config` limpia ese error, porque el del formulario ya es válido.
- **Borrar** quita la entrada, su key y sus ajustes en `"models"`, para que uno nuevo con el mismo id no los herede. Nunca el que está en uso.

### Apariencia

`"appearance": {"theme", "background": "theme" | "terminal", "symbols": "auto" | "unicode" | "simple"}`. El núcleo solo lee y escribe las cadenas; `cli/` las interpreta, y un valor desconocido usa el predeterminado con aviso. Con `NO_COLOR` solo se guardan los símbolos.

### Instrucciones de sistema

`"system_prompt"` es global: no se guarda por conversación. Llave ausente, el predeterminado; `""`, sin mensaje de sistema; otro tipo, el predeterminado con aviso. Máximo 8000 bytes, UTF-8 válido, sin controles salvo `\n` y `\t`. Avisa si mide `history_limit` o más. Al guardar vale desde el siguiente mensaje de la conversación abierta.

### Ajustes del modelo

`"models"` va anidado por proveedor y luego por modelo, para no necesitar un separador que choque con los ids (traen `/` y `:`):

```jsonc
"models": {
  "nvidia": {"z-ai/glm5": {"reasoning": "high", "temperature": 0.6, "top_p": 0.95,
                           "extra": {"chat_template_kwargs": {"clear_thinking": false}}}},
  "custom:omniroute": {"qwen3": {"temperature": 0.2}}
}
```

- **Lo que no se toca no se manda ni se guarda.** Nunca hay valores inventados: en OpenAI, los GPT-5 de razonamiento solo aceptan `temperature` 1.
- Campos y rangos (`model_param_limits`, la única tabla): `reasoning` (`off` | `low` | `medium` | `high`), `temperature` 0 a 2 (en `anthropic`, 0 a 1), `top_p` mayor que 0 y hasta 1, `top_k` 1 a 1000, `max_tokens` 1 a 1 000 000 (en `openai` se manda como `max_completion_tokens`), `frequency_penalty` y `presence_penalty` −2 a 2, `seed` 0 a 2147483647, `context_window` 1024 a 10 000 000 (solo Moss Code; nunca se manda, y el RPC la conserva sin enseñarla) y `extra` (objeto).
- **Al cargar,** solo los del modelo en uso (ya con `CHAT_MODEL`). Un valor inválido queda en Predeterminado con aviso, y una llave desconocida se ignora con aviso. Los avisos pasan por `md::sanitize`: traen texto del archivo.
- **Al guardar,** un modelo sin ajustes se quita, y también un proveedor sin modelos. Si `"models"` o el proveedor no son objetos, no se toca nada (error `Config`).
- **Razonamiento por proveedor** (`reasoning_fields`, la única tabla, con una prueba por fila). No se adivina el formato de un modelo: para lo que no cubre está el JSON avanzado.

  | Proveedor | Bajo / Medio / Alto | Apagado | Comprobado (31 oct 2026) |
  |---|---|---|---|
  | `openai`, `gemini` | `"reasoning_effort": "low"` / `"medium"` / `"high"` | `"reasoning_effort": "none"` | Gemini acepta Alto, pero no devuelve el texto del pensamiento (solo un `thought_signature`, que se ignora) |
  | `openrouter` | `"reasoning": {"effort": …}` | `"reasoning": {"effort": "none"}` | Sin probar |
  | `nvidia` | `"chat_template_kwargs": {"enable_thinking": true}` (los tres niveles) | `{"enable_thinking": false}` | Encender y apagar, con Nemotron. Con Predeterminado ya razona |
  | `anthropic` | `"thinking": {"type": "enabled", "budget_tokens": 1024 / 4096 / 16384}` | no se manda nada | Sin probar |
  | los demás y `custom:<id>` | `"reasoning_effort": …` | `"reasoning_effort": "none"` | OpenAI por un endpoint propio acepta Alto |

  En Anthropic, `budget_tokens` debe ser menor que el máximo de salida: en Predeterminado se manda presupuesto + 4096, y un máximo que no pasa del presupuesto es error de validación.
- **JSON avanzado** (`extra`): hasta 8 KiB, mezclado **al final** del cuerpo con JSON Merge Patch (RFC 7386). `model`, `messages`, `stream`, `stream_options`, `tools` y `tool_choice` las pone Moss: cambiarlas es error al validar.
- **Vista previa** (`request_preview`): el mismo `request_json` que se manda, con `messages` resumido. La key va en la cabecera y nunca aparece.
- Un 400 o 422 en una petición con ajustes agrega al error que puede ser un ajuste, sin reintentar.

### Moss Code

`"code"`: los límites (`load_code_limits`) y `"sandbox"` (`load_sandbox_settings`). Moss solo la lee, y nada de `.moss/` la cambia. Un `mode` que no se entiende es `auto`, nunca `off`. Llaves y rangos: [19-moss-code-uso.md](19-moss-code-uso.md#límites-del-turno).

### Conversaciones guardadas

Un archivo `<id>.json` por conversación (versión 1, `id` = `AAAAMMDD-HHMMSS-xxxxxx`), 0600 en una carpeta 0700. Si la carpeta ya existía (`CHAT_DATA_DIR`), sus permisos no se tocan.

- `messages` son pares `user` → `assistant` completos, al menos uno, y nunca `system`. Otra cosa hace ilegible el archivo: así uno editado a mano no manda dos `User` seguidos ni un segundo `System`.
- Se guarda solo tras cada par terminado. Cada respuesta lleva su `model` y su `finish_reason`.
- Al cargar se anteponen las instrucciones de sistema vigentes.
- **`"search"`** (opcional, en el `user`): consulta, fecha y resultados ya recortados. Al cargar se rehace el bloque con la fecha guardada y un nonce nuevo. Un resultado cuya `url` no pasa `is_web_url` se descarta.
- **`"reasoning"`** (opcional, en el `assistant`): hasta 256 KiB; si pasa, se recorta sin partir UTF-8 y lo dice.
- Las llaves desconocidas se ignoran: por eso agregar una opcional no cambia la versión.
- Un archivo ilegible o de versión desconocida se lista, y nunca se sobrescribe ni se borra.

Las sesiones de Moss Code van en `<carpeta de datos>/code/sessions/`, con las mismas reglas: [18-moss-code.md](18-moss-code.md#7-sesiones-y-contexto).

### Diagnóstico

- `CHAT_DEBUG_SSE`: por cada intento, fecha, modelo, estado HTTP y cuerpo crudo de la respuesta. Nunca cabeceras, la key ni la petición.
- `CHAT_DEBUG_KEYS`: de un carácter, solo la longitud, nunca el texto: por ahí pasa la API key.
- Si no se puede escribir, Moss sigue sin avisar.
