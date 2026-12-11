#pragma once

// Lectura sub-frame por sondeo (NVENC con enableSubFrameWrite): la GPU va escribiendo los slices de un cuadro en el
// bitstream y aquí se sondea sin esperar; cada vez que aparece un slice nuevo se entregan los bytes nuevos.
// Sin dependencias del driver: el codificador pasa funciones para bloquear el bitstream, medir el tiempo y esperar,
// así la lógica se prueba con un driver simulado.
//
// Reglas:
//  - Un trozo intermedio sale cuando el número de slices terminados crece. El cliente concatena los trozos antes de
//    decodificar, así que no hace falta cortar en el borde de un NAL; el último byte disponible se retiene siempre
//    para que el trozo final (last) nunca quede vacío.
//  - `encoder_done` (hwEncodeStatus == 2 en NVENC) cierra el cuadro con lo que falte.
//  - Si la señal no llega antes de `deadline`, un lock bloqueante (espera el cuadro completo) lo cierra.
//    `missing_done_signal` distingue un driver que no da la señal (ya estaba todo escrito) de una GPU lenta.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lancast::subframe {

// Estado del bitstream mientras está bloqueado.
struct LockView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;      // Bytes escritos hasta ahora (acumulado desde el inicio del cuadro).
    std::uint32_t slices = 0;  // Slices terminados hasta ahora; 0 si el driver no lo informa.
    bool encoder_done = false; // El codificador terminó el cuadro.
    bool keyframe = false;     // El lock ya informa que es un cuadro clave.
};

enum class LockStatus { Ok, Busy, Error };

struct Chunk {
    std::vector<std::uint8_t> data;
    std::uint8_t index = 0;  // 0, 1, 2… dentro del cuadro.
    bool last = false;
    bool keyframe = false;
};

struct Params {
    bool poll = true;                      // false: un solo lock bloqueante (cuadro completo en un trozo).
    std::chrono::microseconds deadline{};  // Plazo para la señal de fin, desde que empieza la lectura.
    std::chrono::microseconds poll_interval{250};
    std::uint32_t slice_count = 1;         // Slices configurados por cuadro.
    bool keyframe = false;                 // Se sabe de antemano que es clave (IDR pedido o primer cuadro).
};

struct Outcome {
    bool completed = false;            // Se entregó el trozo final.
    bool timed_out = false;            // Lo cerró el lock bloqueante tras vencer el plazo.
    bool missing_done_signal = false;  // Al vencer el plazo ya estaba todo escrito: el driver no da la señal.
};

// lock(bool blocking, visit) -> LockStatus: bloquea el bitstream, llama visit(const LockView&) y lo desbloquea.
// now() -> time_point de steady_clock; wait(microseconds) espera; emit(Chunk&&) entrega; running() -> bool.
template <class Lock, class Now, class Wait, class Emit, class Running>
Outcome read_frame(const Params& p, Lock&& lock, Now&& now, Wait&& wait, Emit&& emit, Running&& running) {
    Outcome out;
    const auto deadline = now() + p.deadline;
    bool keyframe = p.keyframe;
    std::size_t sent = 0;
    std::uint32_t slices_seen = 0;
    std::uint8_t index = 0;

    while (running()) {
        const bool blocking = !p.poll || out.timed_out;
        Chunk chunk;
        bool done = false;
        std::size_t size = 0;
        std::uint32_t slices = 0;
        const LockStatus st = lock(blocking, [&](const LockView& v) {
            done = blocking || v.encoder_done;
            keyframe = keyframe || v.keyframe;
            size = v.size;
            slices = v.slices;
            if (done) {
                if (v.size > sent) chunk.data.assign(v.data + sent, v.data + v.size);
            } else if (v.slices > slices_seen && v.size > sent + 1) {
                chunk.data.assign(v.data + sent, v.data + v.size - 1);
                slices_seen = v.slices;
            }
        });
        if (st == LockStatus::Busy && !blocking) {
            if (now() >= deadline) out.timed_out = true;
            else wait(p.poll_interval);
            continue;
        }
        if (st != LockStatus::Ok) return out;  // Error: si ya salieron trozos, el cliente descarta el cuadro incompleto.

        if (!chunk.data.empty()) {
            sent += chunk.data.size();
            chunk.index = index++;
            chunk.last = done;
            chunk.keyframe = keyframe;
            emit(std::move(chunk));
            if (done) out.completed = true;
        }
        if (done) return out;
        if (now() >= deadline) {
            out.timed_out = true;
            out.missing_done_signal = size > 0 && (slices == 0 || slices >= p.slice_count);
        } else {
            wait(p.poll_interval);
        }
    }
    return out;
}

// Decide cuándo dejar de sondear: tras `limit` cuadros seguidos en los que el driver no dio la señal de fin.
// Un cuadro cerrado por la señal reinicia la cuenta; uno lento por GPU cargada (sin todo escrito) no cuenta.
class DoneSignalWatch {
public:
    explicit DoneSignalWatch(int limit) : limit_(limit) {}

    // true si hay que dejar de sondear a partir de ahora.
    bool add(const Outcome& o) {
        if (!o.timed_out) {
            misses_ = 0;
            return false;
        }
        return o.missing_done_signal && ++misses_ >= limit_;
    }

private:
    int limit_;
    int misses_ = 0;
};

}  // namespace lancast::subframe
