#pragma once

#include <cstdint>
#include <functional>

// Trabajo repartido entre los hilos del grupo de Windows (thread pool). Quien llama solo dice en cuántos trozos se
// puede dividir; cuántos hilos corren a la vez lo decide el sistema según los procesadores libres en cada momento,
// así que varias imágenes a la vez, o un equipo ocupado, no crean hilos de más.

// Procesadores que puede usar este proceso, contando su afinidad: por encima, más trozos no aceleran nada.
uint32_t AvailableProcessors();

// Mientras vive, lo que haga este hilo no se reparte (AvailableProcessors() es 1). Para el trabajo que nadie espera:
// repartido ocuparía todos los procesadores y retrasaría el dibujo.
class UndividedScope {
public:
    UndividedScope();
    ~UndividedScope();
    UndividedScope(const UndividedScope&) = delete;
    UndividedScope& operator=(const UndividedScope&) = delete;
};

// Llama a work(k) para cada k de [0, count) y vuelve cuando han acabado todos. El hilo que llama también trabaja:
// si no hay otro libre, los hace él todos. Si alguno lanza una excepción, se relanza aquí la primera.
void ParallelFor(uint32_t count, const std::function<void(uint32_t)>& work);

// Las filas de una imagen, por bloques: work(y0, y1) procesa las filas [y0, y1). Si es pequeña, sin otros hilos.
void ParallelRows(uint32_t width, uint32_t height, const std::function<void(uint32_t, uint32_t)>& work);
