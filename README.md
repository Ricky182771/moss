<p align="center"><img src="packaging/linux/io.github.ricky182771.moss.svg" width="96" alt="Logo de Moss"></p>

# Moss

[![CI](https://github.com/Ricky182771/moss/actions/workflows/ci.yml/badge.svg)](https://github.com/Ricky182771/moss/actions/workflows/ci.yml)

Un harness para chat y agentes de IA, escrito en C++, con terminal y GUI en Flutter.

- Trae tu propia API key (NVIDIA NIM, Gemini, OpenRouter, OpenAI, otros compatibles con OpenAI) o un servidor local como Ollama.
- `moss` (terminal) y `moss-gui` (ventana), con los mismos chats y la misma configuración.
- `moss code`: el agente explora tu proyecto, edita archivos y corre comandos (en Linux) con tu aprobación.
- Razonamiento visible y búsqueda web con fuentes (`/buscar`, con una key de [Tavily](https://tavily.com)).

<p align="center">
  <img src="guias/img/chat-oscuro.png" width="49%" alt="Moss: una conversación con código y el pensamiento del modelo plegado">
  <img src="guias/img/configuracion-oscuro.png" width="49%" alt="Moss: Configuración, eligiendo el proveedor de IA">
</p>

## Descargas

En [releases](https://github.com/Ricky182771/moss/releases); cómo instalar, en [guias/instalar.md](guias/instalar.md).

| Sistema | Archivo |
|---|---|
| Windows 10 u 11 (64 bits) | `moss-<versión>-windows-x64.zip` |
| Fedora | `moss-<versión>-1.x86_64.rpm` |
| Debian 12, Ubuntu 22.04 o más nuevos | `moss_<versión>-1_amd64.deb` |
| Otro Linux x86_64 | `moss-<versión>-linux-x86_64.tar.gz` |

## Configurar

1. Abre `moss` o `moss-gui` y pulsa F2.
2. Elige tu proveedor y pega tu API key.
3. Elige un modelo y guarda.

Los detalles, en [guias/configurar.md](guias/configurar.md).

## Documentación

- [Usar la terminal](guias/uso.md) · [Moss Code](guias/19-moss-code-uso.md) · [Configurar](guias/configurar.md)
- [Protocolo de `moss-rpc`](rpc/PROTOCOL.md), para hacer otra interfaz.
- Compilar: [la terminal](guias/11-compilacion.md) y [la GUI](gui/README.md).
- Contribuir: [reglas del proyecto](AGENTS.md) y [empaquetado](guias/17-empaquetado.md).

## Privacidad

Sin telemetría. Tus mensajes van solo al proveedor que configures, y la consulta a Tavily solo cuando usas `/buscar`. Al abrir la configuración, Moss pide la lista de modelos a tu proveedor. Los chats se guardan en tu computadora.

## Licencia

GPL-3.0-or-later ([LICENSE](LICENSE)). Los paquetes traen `AVISOS-TERCEROS.txt`.
