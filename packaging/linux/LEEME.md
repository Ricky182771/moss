# Moss @VERSION@ para Linux (x86_64)

Esta carpeta trae todo junto: la interfaz gráfica (`moss-gui`), la de terminal
(`moss`) y `moss-rpc` (lo usa la gráfica).
Se puede poner en cualquier lugar; los programas se buscan entre sí aquí mismo.

## Dependencias del sistema

Fedora:

```bash
sudo dnf install gtk3 libcurl libglvnd-egl libglvnd-gles
```

Debian 12, Ubuntu 22.04 o más nuevos:

```bash
sudo apt install libgtk-3-0 libcurl4 libegl1 libgles2
```

## Correrlo

```bash
./moss-gui          # la interfaz gráfica
./moss              # la de terminal
```

La configuración y las conversaciones quedan en `~/.config/moss` y
`~/.local/share/moss`, no en esta carpeta.

## En el menú de aplicaciones (opcional)

```bash
mkdir -p ~/.local/bin ~/.local/share
ln -sf "$PWD/moss-gui" "$PWD/moss" ~/.local/bin/
cp -r share/* ~/.local/share/
```


## Licencias

`LICENSE` (Moss, GPL v3 o, a tu elección, cualquier versión posterior) y `AVISOS-TERCEROS.txt` (lo de terceros que va adentro).
