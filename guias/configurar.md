# Configurar Moss

Para quien usa Moss: la pantalla de configuración (F2 en la terminal, Configuración en la ventana), los archivos y las variables de entorno. Las reglas exactas de cada llave están en [07-configuracion.md](07-configuracion.md).

## Proveedor y modelo

Abre la configuración con **F2** o con la fila `⚙ Configuración` de la barra. Si falta la key o el modelo, Moss la abre solo.

1. Elige el proveedor.
2. Pega tu API key (se ve como `•••`).
3. Elige el modelo de la lista y guarda. Vale desde el siguiente mensaje, sin reiniciar.

Con el filtro de modelos, ↑/↓ mueven el resaltado y Enter elige. Si la lista falla, escribe el modelo a mano. Esc o Cancelar cierran sin guardar; si hay cambios, pregunta: **s** los descarta, **n** no y **Esc** cancela la pregunta. No se abre mientras hay una respuesta en curso. También puedes cambiar de modelo desde la caja, con [`/model`](uso.md#cambiar-de-modelo-con-model).

| Proveedor | Id | URL base | Lista de modelos |
|---|---|---|---|
| NVIDIA NIM | `nvidia` | `https://integrate.api.nvidia.com/v1` | sí |
| OpenAI | `openai` | `https://api.openai.com/v1` | sí |
| Google Gemini | `gemini` | `https://generativelanguage.googleapis.com/v1beta/openai` | sí |
| Anthropic (Claude) | `anthropic` | `https://api.anthropic.com/v1` | no documentada: escribe el modelo |
| Groq | `groq` | `https://api.groq.com/openai/v1` | no confirmada |
| OpenRouter | `openrouter` | `https://openrouter.ai/api/v1` | sí |
| Mistral | `mistral` | `https://api.mistral.ai/v1` | sí |
| DeepSeek | `deepseek` | `https://api.deepseek.com` | sí |
| Together AI | `together` | `https://api.together.ai/v1` | sí |
| xAI (Grok) | `xai` | `https://api.x.ai/v1` | no confirmada |
| Cerebras | `cerebras` | `https://api.cerebras.ai/v1` | no confirmada |
| Ollama (local) | `ollama` | `http://localhost:11434/v1` | sí (sin key) |

"No confirmada" no quiere decir que falle: Moss la pide igual.

**Dónde se guarda la key:** cifrada con tu sesión, una por proveedor, nunca en `config.json`, en los chats ni en los archivos de diagnóstico.

- **Linux:** en el llavero del sistema (GNOME Keyring, KWallet u otro que ofrezca Secret Service), como `Moss: API keys`. Puede pedirte su contraseña. Si cancelas, Moss abre igual y lo dice; abre F2 para intentarlo otra vez. Necesita `libsecret`, que casi todos los escritorios traen.
- **Windows:** en `credentials.json`, cifrada con tu cuenta (DPAPI). Solo tu usuario, en esa computadora, puede abrirla.
- **Sin llavero** (un servidor, un escritorio sin él): en `credentials.json` **sin cifrar**, y Moss te lo dice al guardarla. Solo tu usuario puede leerlo; si alguien le abre los permisos, Moss no lo lee y te pide correr `chmod 600`. Si después hay un llavero, se pasan solas.

Las keys que ya tenías se cifran solas la primera vez que abres esta versión. En el llavero no viajan: si copias tu configuración a otra computadora, escribe ahí la key otra vez.

Por SSH, con el llavero bloqueado, nadie vería el diálogo: desbloquéalo en tu sesión o usa `CHAT_API_KEY`. Para no usar el llavero, `CHAT_KEY_STORE=file`; quedan sin cifrar.

Una key que empieza con `$`, trae espacios o mide menos de 20 caracteres no se guarda: suele ser el nombre de una variable o una key cortada al copiarla.

**Servidor local:** elige `Ollama (local)` o agrega un endpoint como `http://localhost:8080/v1`. Solo se acepta `http://` para `localhost`, `127.0.0.1` o `[::1]`, y ahí la key es opcional. Cualquier otro necesita `https://`, para que la key y la conversación no viajen sin cifrar.

## Endpoints personalizados

Para un servidor que no está en la tabla (OmniRoute, LiteLLM, vLLM, llama.cpp…):

1. En **F2 → Proveedor de IA**, elige `Agregar endpoint…`, la última fila.
2. Escribe un **Nombre** (hasta 40 caracteres), la **URL base** y, si la pide, la **API key**.
3. Pulsa **Actualizar** para pedir la lista de modelos, o escribe el modelo, y **Guardar**. Queda en uso.

Puedes tener hasta 20. Cada uno tiene un **id** que sale del nombre (`Servidor del lab` → `servidor-del-lab`) y no cambia: es lo que escribes en `/model`. **[Borrar endpoint]** lo quita junto con su key y sus ajustes; el que está en uso no se puede borrar.

La URL normalmente termina en `/v1`. Moss no sigue redirecciones: si el servidor responde con una, el error dice a dónde y, si puede, qué URL usar.

## Archivos y variables

| Sistema | `config.json` y `credentials.json` |
|---|---|
| Linux | `~/.config/moss/` (o `$XDG_CONFIG_HOME/moss/`) |
| Windows | `%APPDATA%\moss\` |
| [Modo portable](#modo-portable) | `datos/`, junto al ejecutable |

`config.json` se puede editar a mano; al guardar, Moss conserva las llaves que no conoce. Lo que no sirve se ignora con un aviso al arrancar.

```json
{
    "provider": "custom:omniroute",
    "model": "qwen3",
    "endpoints": [
        {"id": "omniroute", "name": "OmniRoute", "base_url": "https://mi-gateway.example/v1"}
    ],
    "timeout_seconds": 120,
    "history_limit": 32000,
    "appearance": {"theme": "catppuccin-mocha", "background": "theme", "symbols": "auto"},
    "system_prompt": "Responde en español, paso a paso."
}
```

Las variables ganan sobre lo guardado, y su campo en F2 queda bloqueado con `(definido por CHAT_…)`:

| Variable | Qué define |
|---|---|
| `CHAT_API_KEY` | La key del proveedor |
| `CHAT_BASE_URL` | La URL base |
| `CHAT_MODEL` | El modelo |
| `CHAT_TIMEOUT` | Segundos de espera (120) |
| `CHAT_HISTORY_LIMIT` | Cuánto historial se manda, en bytes (32000; `0`, sin límite) |
| `CHAT_SEARCH_API_KEY` | La key de Tavily |
| `CHAT_DATA_DIR` | La carpeta de los chats |
| `CHAT_DOWNLOAD_DIR` | La carpeta de `/guardar` y `/exportar` |

**Historial largo:** si la conversación pasa del límite, los mensajes más viejos no se mandan y la línea de estado lo avisa. Si el servidor la rechaza por larga, Moss recorta a la mitad y reintenta una vez. El límite cuenta bytes, no tokens (los acentos cuentan doble), así que una petición todavía puede pasar de la ventana del modelo. Algunos servidores la recortan por su cuenta: Ollama quita los mensajes más viejos sin avisar, y OpenRouter puede quitar los de en medio.

## Colores y accesibilidad

Se aplican al guardar.

- **Tema:** `Catppuccin Mocha` usa sus propios colores; `De la terminal`, los 16 de tu terminal.
- **Fondo:** `Del tema` lo pinta en toda la pantalla; `Transparente` deja el de tu terminal.
- **Símbolos:** `Sencillos` cambia los que no tienen las fuentes de la consola de Windows 10 (`⚙` → `*`, `☑` → `[x]`, `●` → `•`…). `Automático` los usa solo ahí. El texto de las respuestas no cambia.

Si tu terminal no muestra 24 bits, los colores se aproximan. Con `NO_COLOR` definida se usa `De la terminal` con fondo transparente, y solo se pueden elegir los símbolos.

## Configuración del modelo

Tres pestañas: ← y → las cambian cuando tienen el foco.

- **Instrucciones:** el mensaje de sistema, igual para todos los modelos ([abajo](#instrucciones-del-sistema)).
- **Parámetros:** razonamiento, temperatura, Top P, Top K, máx. tokens, penalizaciones, semilla y ventana (solo para [Moss Code](19-moss-code-uso.md#contexto)). Se guardan **por proveedor y modelo**. Lo que dejas en **Predeterminado** no se manda. Cada campo dice su rango; el razonamiento, qué hace con tu proveedor (en NIM, los tres niveles solo lo encienden).
- **Avanzado:** un objeto JSON que se mezcla al final de la petición, para lo que el formulario no cubre, como `{"chat_template_kwargs": {"thinking": true}}`. Gana sobre el formulario, y `null` quita una llave. Abajo se ve el JSON exacto que se mandaría, sin la conversación ni la key.

Si el servidor rechaza una petición con ajustes, el error dice que puede ser uno de ellos.

## Instrucciones del sistema

Se mandan al principio de cada conversación, también de las guardadas, y valen desde el siguiente mensaje. En el campo, Enter agrega un salto de línea y Tab cambia de campo. **Restaurar predeterminado** vuelve a las de fábrica: `Eres un asistente útil. Responde en español, de forma clara y concisa.`

- Vacías (`"system_prompt": ""`), no se manda ningún mensaje de sistema. Sirve con modelos locales que rechazan el rol `system`.
- Miden hasta 8000 bytes. Cuentan para el límite del historial, pero nunca se recortan: si son muy largas, la pantalla avisa.

## Búsqueda web

`/buscar` seguido de tu pregunta consulta [Tavily](https://tavily.com) y el modelo responde citando cada dato con `[n]`. Debajo salen las **Fuentes**, que vienen de la búsqueda y no del modelo, que podría inventarlas. Funciona con cualquier modelo.

**La key:** crea una cuenta en [app.tavily.com](https://app.tavily.com) (no pide tarjeta), copia tu key y pégala en **F2 → Búsqueda web**. El plan gratuito da 1,000 créditos al mes y cada `/buscar` gasta 1.

- Si la búsqueda falla o no trae resultados, no se pregunta al modelo y el texto regresa a la caja.
- Son 5 resultados, con México como país y la búsqueda segura siempre activa.
- Los chats guardan los resultados: al abrirlos, las fuentes siguen ahí.
- **Privacidad:** a Tavily solo se envía tu consulta, nunca la conversación. Lo que llega se le pasa al modelo marcado como datos, con la instrucción de ignorar cualquier orden que traiga.

## Conversaciones guardadas

Cada chat se guarda solo después de cada respuesta completa, un archivo `.json` por chat, en `~/.local/share/moss/conversations` (en Windows, `%LOCALAPPDATA%\moss\conversations`; en modo portable, `datos/conversations`), o en `CHAT_DATA_DIR`.

Los archivos tienen **el texto completo de tus conversaciones**; en Linux, solo tu usuario puede leerlos. Para borrar uno, Supr en la barra de conversaciones; para borrarlos todos, borra la carpeta. Uno dañado o de una versión más nueva sale como ilegible, y Moss no lo toca.

## Moss Code

`moss code` lee la sección `"code"` de `config.json`, que se escribe a mano: los [límites del turno](19-moss-code-uso.md#límites-del-turno) y el [aislamiento](19-moss-code-uso.md#aislamiento) de los comandos.

## Modo portable

Con un archivo `moss.portable` junto al ejecutable (el ZIP de Windows trae `moss.portable.ejemplo` para renombrarlo), la configuración, la key y los chats van a la carpeta `datos/`, ahí mismo. Sirve para llevar Moss en una memoria USB y para una computadora que se restaura al reiniciar. Funciona en Windows y en Linux.

- Las descargas y las variables `CHAT_*` funcionan igual.
- F2 → Proveedor de IA dice al pie `Modo portable: datos en <ruta>`.
- Si no se puede escribir en `datos/`, Moss no abre y dice por qué. Nunca usa en silencio la carpeta de tu usuario.

**La key no viaja en la memoria:** queda cifrada con tu usuario de esa computadora, así que en otra Moss te la pide otra vez. **Si ya llevabas una en claro, la primera computadora donde abras esta versión se queda con ella** y la memoria ya no la trae: ábrela primero en la tuya y ten a la mano la key para las demás. En una computadora que se restaura al reiniciar, la key se pierde en cada reinicio; ahí usa `CHAT_KEY_STORE=file`. En Linux, al terminar en una ajena, borra también `Moss: API keys` de su llavero. En Linux sin llavero, o con `CHAT_KEY_STORE=file`, sí queda en texto plano junto al ejecutable, y quien pueda abrir la carpeta puede usarla. Usa **una key por computadora, con tope de gasto diario** (en OpenRouter, `limit` con `limit_reset: daily`): una key copiada gasta a lo más un día, y se revoca sin tocar las demás. En Linux, una USB con FAT32 o exFAT no guarda permisos y Moss no lee ahí `credentials.json`: usa `CHAT_API_KEY` o una partición ext4.

## Depuración

Dos variables guardan un registro para diagnosticar. Borra el archivo después.

- `CHAT_DEBUG_SSE=/ruta/archivo`: cada respuesta del servidor, cruda. No guarda la key ni lo que envías, pero **sí las respuestas del modelo**.
- `CHAT_DEBUG_KEYS=/ruta/archivo`: cada tecla, clic o pegado que recibe la terminal. De lo que escribes solo guarda la longitud, nunca el texto.

```bash
CHAT_DEBUG_SSE=/tmp/moss-sse.txt moss
```
