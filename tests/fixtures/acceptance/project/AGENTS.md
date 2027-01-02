# texto

Una biblioteca chica de C++20 para trabajar con texto. Sin dependencias.

- Las funciones se declaran en `include/texto/texto.h` y se implementan en `src/texto.cpp`.
- Cada función tiene sus pruebas en `tests/test_texto.cpp`, con la macro `CHECK`.
- Comentarios en español; identificadores en inglés.

Compilar y probar:

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```
