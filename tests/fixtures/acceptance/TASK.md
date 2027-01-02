Agrega a la biblioteca la función `std::string human_size(std::uint64_t bytes)`, en el namespace `texto`, que da un tamaño en bytes como lo leería una persona:

- Las unidades son B, KiB, MiB, GiB y TiB, de 1024 en 1024. Se usa la más grande en la que el número es al menos 1.
- En B, sin decimales: `0 B`, `1023 B`. En las demás, siempre con un decimal, redondeado: `1.0 KiB`, `1.5 KiB`.
- El número que se muestra nunca es 1024 o más, salvo en TiB, que es la última unidad.

Agrega sus pruebas junto a las que ya hay, sin quitar ninguna. Comprueba que todo compila y que las pruebas pasan. Al final, dime qué corriste y qué resultado dio.
