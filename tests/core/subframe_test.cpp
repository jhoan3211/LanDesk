// Lectura sub-frame (NVENC con enableSubFrameWrite) contra un driver simulado: cuándo sale cada trozo, cómo se
// cierra el cuadro con y sin la señal de fin del driver, y que el cliente reconstruye exactamente el cuadro original.

#include <gtest/gtest.h>

#include <random>

#include "lancast/core/media.hpp"
#include "lancast/core/subframe.hpp"

using namespace lancast;
using namespace lancast::subframe;

namespace {

using Clock = std::chrono::steady_clock;

// Un sondeo del driver: qué devolvería nvEncLockBitstream con doNotWait = 1.
struct Step {
    LockStatus status = LockStatus::Ok;
    std::size_t size = 0;      // bitstreamSizeInBytes acumulado.
    std::uint32_t slices = 0;  // numSlices.
    bool done = false;         // hwEncodeStatus == 2.
};

// Driver simulado: recorre un guion de sondeos (el último se repite) y el lock bloqueante devuelve el cuadro entero.
// El reloj solo avanza con las esperas del lector, así el plazo es determinista.
struct FakeDriver {
    std::vector<std::uint8_t> frame;
    std::vector<Step> steps;
    bool keyframe_at_end = false;  // pictureType = IDR recién al terminar.
    std::size_t polls = 0;
    int blocking_locks = 0;
    Clock::time_point t{};
    Step current{};

    LockStatus lock(bool blocking, const auto& visit) {
        if (blocking) {
            ++blocking_locks;
            current = Step{LockStatus::Ok, frame.size(), 0, false};
        } else {
            current = steps[std::min(polls, steps.size() - 1)];
            ++polls;
        }
        if (current.status != LockStatus::Ok) return current.status;
        LockView v;
        v.data = frame.data();
        v.size = current.size;
        v.slices = current.slices;
        v.encoder_done = current.done;
        v.keyframe = keyframe_at_end && (current.done || blocking);
        visit(v);
        return LockStatus::Ok;
    }
};

struct Emitted {
    Chunk chunk;
    std::size_t poll = 0;           // Sondeo en el que salió.
    std::uint32_t slices_done = 0;  // Slices que el driver llevaba escritos en ese momento.
};

struct Result {
    Outcome outcome;
    std::vector<Emitted> chunks;
};

Params params(std::uint32_t slice_count, bool keyframe = false) {
    Params p;
    p.deadline = std::chrono::milliseconds(20);
    p.poll_interval = std::chrono::microseconds(250);
    p.slice_count = slice_count;
    p.keyframe = keyframe;
    return p;
}

Result run(FakeDriver& d, const Params& p, std::size_t stop_after_polls = SIZE_MAX) {
    Result r;
    r.outcome = read_frame(
        p, [&](bool blocking, const auto& visit) { return d.lock(blocking, visit); }, [&] { return d.t; },
        [&](std::chrono::microseconds us) { d.t += us; },
        [&](Chunk&& c) { r.chunks.push_back(Emitted{std::move(c), d.polls, d.current.slices}); },
        [&] { return d.polls < stop_after_polls; });
    return r;
}

std::vector<std::uint8_t> concat(const std::vector<Emitted>& chunks) {
    std::vector<std::uint8_t> out;
    for (const auto& e : chunks) out.insert(out.end(), e.chunk.data.begin(), e.chunk.data.end());
    return out;
}

std::vector<std::uint8_t> random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> byte(0, 255);
    std::vector<std::uint8_t> v(n);
    for (auto& b : v) b = static_cast<std::uint8_t>(byte(rng));
    return v;
}

// Cuadro de 4 slices (tamaños típicos de 1080p a ~20 Mbps) y sus finales acumulados.
constexpr std::size_t kSlice[] = {11'000, 9'500, 12'000, 10'500};
constexpr std::size_t kEnd1 = kSlice[0];
constexpr std::size_t kEnd2 = kEnd1 + kSlice[1];
constexpr std::size_t kEnd3 = kEnd2 + kSlice[2];
constexpr std::size_t kEnd4 = kEnd3 + kSlice[3];

// Los índices y la bandera `last` forman una secuencia válida para el cliente.
void expect_well_formed(const std::vector<Emitted>& chunks) {
    ASSERT_FALSE(chunks.empty());
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        EXPECT_EQ(chunks[i].chunk.index, i);
        EXPECT_EQ(chunks[i].chunk.last, i + 1 == chunks.size()) << "trozo " << i;
        EXPECT_FALSE(chunks[i].chunk.data.empty()) << "trozo " << i;
    }
}

// Lado cliente real: cada trozo viaja como una unidad propia (frame_id consecutivo, bandera de slice), pasa por
// la paquetización con FEC y el reensamblado, y SliceJoiner lo une. Devuelve los cuadros que llegan al decodificador.
std::vector<media::AssembledFrame> through_network(const std::vector<Emitted>& chunks, std::uint32_t& next_id,
                                                   media::FrameAssembler& a, media::SliceJoiner& j) {
    std::vector<media::AssembledFrame> frames;
    for (const auto& e : chunks) {
        media::EncodedFrameInfo info{++next_id, e.chunk.keyframe, 1000, 500, 0};
        info.slice = true;
        info.slice_index = e.chunk.index;
        info.last_slice = e.chunk.last;
        media::packetize_frame(e.chunk.data, info, 15, [&](std::span<const std::uint8_t> payload) {
            ByteReader r(payload);
            const auto h = media::VideoShardHeader::read(r);
            ASSERT_TRUE(h.has_value());
            if (auto unit = a.add(*h, r.rest())) {
                if (auto f = j.add(std::move(*unit))) frames.push_back(std::move(*f));
            }
        });
    }
    return frames;
}

}  // namespace

// Caso normal: el driver va escribiendo los 4 slices y avisa el fin con el último. Cada slice sale en cuanto aparece,
// antes de que termine el cuadro, y juntos son exactamente el cuadro.
TEST(Subframe, SendsEachSliceAsSoonAsTheGpuWritesIt) {
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 1);
    d.steps = {{LockStatus::Busy},
               {LockStatus::Busy},
               {LockStatus::Ok, kEnd1, 1, false},
               {LockStatus::Ok, kEnd1, 1, false},
               {LockStatus::Ok, kEnd2, 2, false},
               {LockStatus::Ok, kEnd3, 3, false},
               {LockStatus::Ok, kEnd4, 4, true}};
    const Result r = run(d, params(4, true));

    EXPECT_TRUE(r.outcome.completed);
    EXPECT_FALSE(r.outcome.timed_out);
    EXPECT_EQ(d.blocking_locks, 0);
    ASSERT_EQ(r.chunks.size(), 4u);
    expect_well_formed(r.chunks);
    EXPECT_EQ(concat(r.chunks), d.frame);
    // El primer trozo salió con un solo slice escrito: la red empieza con 3/4 del cuadro todavía en la GPU.
    EXPECT_EQ(r.chunks[0].slices_done, 1u);
    EXPECT_EQ(r.chunks[1].slices_done, 2u);
    EXPECT_EQ(r.chunks[2].slices_done, 3u);
    // Cada trozo intermedio es su slice menos el byte retenido (que va al principio del siguiente).
    EXPECT_EQ(r.chunks[0].chunk.data.size(), kSlice[0] - 1);
    EXPECT_EQ(r.chunks[3].chunk.data.size(), kSlice[3] + 1);
    for (const auto& e : r.chunks) EXPECT_TRUE(e.chunk.keyframe);
}

// La señal de fin llega en un sondeo posterior, sin bytes nuevos: el byte retenido evita un trozo final vacío.
TEST(Subframe, FinalChunkIsNeverEmptyWhenDoneArrivesLate) {
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 2);
    d.steps = {{LockStatus::Ok, kEnd2, 2, false}, {LockStatus::Ok, kEnd4, 4, false}, {LockStatus::Ok, kEnd4, 4, true}};
    const Result r = run(d, params(4));

    EXPECT_TRUE(r.outcome.completed);
    ASSERT_EQ(r.chunks.size(), 3u);
    expect_well_formed(r.chunks);
    EXPECT_EQ(r.chunks.back().chunk.data.size(), 1u);
    EXPECT_EQ(concat(r.chunks), d.frame);
}

// Lo que sale del lector, pasado por la red real del proyecto (paquetes + FEC + reensamblado + SliceJoiner): el
// decodificador recibe el cuadro original byte a byte, aunque los cortes no caigan en el borde de un NAL. Dos cuadros
// seguidos, el segundo marcado clave recién al final, para ver que la bandera llega igual.
TEST(Subframe, ClientRebuildsTheExactFrame) {
    media::FrameAssembler a;
    media::SliceJoiner j;
    std::uint32_t next_id = 0;

    FakeDriver d1;
    d1.frame = random_bytes(kEnd4, 3);
    d1.steps = {{LockStatus::Ok, kEnd1, 1, false}, {LockStatus::Ok, kEnd2, 2, false},
                {LockStatus::Ok, kEnd3, 3, false}, {LockStatus::Ok, kEnd4, 4, true}};
    const auto f1 = through_network(run(d1, params(4)).chunks, next_id, a, j);

    FakeDriver d2;
    d2.frame = random_bytes(kEnd4 + 777, 4);
    d2.keyframe_at_end = true;
    d2.steps = {{LockStatus::Ok, 5'000, 1, false}, {LockStatus::Ok, 21'000, 3, false}, {LockStatus::Ok, kEnd4 + 777, 4, true}};
    const auto f2 = through_network(run(d2, params(4)).chunks, next_id, a, j);

    ASSERT_EQ(f1.size(), 1u);
    ASSERT_EQ(f2.size(), 1u);
    EXPECT_EQ(f1[0].data, d1.frame);
    EXPECT_EQ(f2[0].data, d2.frame);
    EXPECT_FALSE(f1[0].info.keyframe);
    EXPECT_TRUE(f2[0].info.keyframe);
    EXPECT_EQ(j.take_lost(), 0u);
    EXPECT_EQ(a.take_lost(), 0u);
}

// Driver que escribe todo pero nunca marca el fin: al vencer el plazo (20 ms) el lock bloqueante cierra el cuadro, y
// tras 5 cuadros así se deja de sondear.
TEST(Subframe, DriverWithoutDoneSignalFallsBackToWholeFrames) {
    DoneSignalWatch watch(5);
    for (int frame = 1; frame <= 5; ++frame) {
        FakeDriver d;
        d.frame = random_bytes(kEnd4, 10 + frame);
        d.steps = {{LockStatus::Ok, kEnd1, 1, false}, {LockStatus::Ok, kEnd2, 2, false},
                   {LockStatus::Ok, kEnd3, 3, false}, {LockStatus::Ok, kEnd4, 4, false}};
        const Result r = run(d, params(4));

        EXPECT_TRUE(r.outcome.completed);
        EXPECT_TRUE(r.outcome.timed_out);
        EXPECT_TRUE(r.outcome.missing_done_signal);
        EXPECT_EQ(d.blocking_locks, 1);
        expect_well_formed(r.chunks);
        EXPECT_EQ(concat(r.chunks), d.frame);
        EXPECT_GE(d.t - Clock::time_point{}, std::chrono::milliseconds(20));
        EXPECT_EQ(watch.add(r.outcome), frame == 5) << "cuadro " << frame;
    }
}

// GPU cargada: el cuadro tarda más que el plazo pero el driver sí da señales. No cuenta como driver roto.
TEST(Subframe, SlowGpuDoesNotDisablePolling) {
    DoneSignalWatch watch(5);
    for (int frame = 0; frame < 10; ++frame) {
        FakeDriver d;
        d.frame = random_bytes(kEnd4, 30 + frame);
        d.steps = {{LockStatus::Busy}};  // Ni un slice antes del plazo.
        const Result r = run(d, params(4));

        EXPECT_TRUE(r.outcome.completed);
        EXPECT_TRUE(r.outcome.timed_out);
        EXPECT_FALSE(r.outcome.missing_done_signal);
        ASSERT_EQ(r.chunks.size(), 1u);
        EXPECT_EQ(r.chunks[0].chunk.data, d.frame);
        EXPECT_FALSE(watch.add(r.outcome));
    }
    // A mitad de camino también: slices 1-2 escritos, el resto tarde.
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 50);
    d.steps = {{LockStatus::Ok, kEnd2, 2, false}};
    const Result r = run(d, params(4));
    EXPECT_FALSE(r.outcome.missing_done_signal);
    EXPECT_EQ(concat(r.chunks), d.frame);
    EXPECT_FALSE(watch.add(r.outcome));
}

// Un cuadro cerrado por la señal reinicia la cuenta: hacen falta 5 fallos seguidos.
TEST(Subframe, DoneSignalWatchNeedsConsecutiveMisses) {
    DoneSignalWatch watch(5);
    const Outcome miss{true, true, true};
    const Outcome ok{true, false, false};
    for (int i = 0; i < 4; ++i) EXPECT_FALSE(watch.add(miss));
    EXPECT_FALSE(watch.add(ok));
    for (int i = 0; i < 4; ++i) EXPECT_FALSE(watch.add(miss));
    EXPECT_TRUE(watch.add(miss));
}

// Driver que no informa numSlices: no se sabe dónde termina cada slice, así que sale el cuadro entero al final.
TEST(Subframe, WithoutSliceCountSendsWholeFrame) {
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 60);
    d.steps = {{LockStatus::Ok, kEnd1, 0, false}, {LockStatus::Ok, kEnd3, 0, false}, {LockStatus::Ok, kEnd4, 0, true}};
    const Result r = run(d, params(4));
    EXPECT_TRUE(r.outcome.completed);
    EXPECT_FALSE(r.outcome.timed_out);
    ASSERT_EQ(r.chunks.size(), 1u);
    EXPECT_EQ(r.chunks[0].chunk.data, d.frame);
}

// Sin sondeo (encode() síncrono o sondeo desactivado): un lock bloqueante, un trozo con el cuadro completo.
TEST(Subframe, WithoutPollingReadsWholeFrameAtOnce) {
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 70);
    d.steps = {{LockStatus::Ok, kEnd1, 1, false}};
    Params p = params(4);
    p.poll = false;
    const Result r = run(d, p);
    EXPECT_TRUE(r.outcome.completed);
    EXPECT_EQ(d.polls, 0u);
    EXPECT_EQ(d.blocking_locks, 1);
    ASSERT_EQ(r.chunks.size(), 1u);
    EXPECT_TRUE(r.chunks[0].chunk.last);
    EXPECT_EQ(r.chunks[0].chunk.data, d.frame);
}

// Error del driver a mitad de cuadro: no se marca completo, y el cliente descarta la parte que llegó sin romper el
// cuadro siguiente.
TEST(Subframe, LockErrorDropsOnlyThatFrame) {
    media::FrameAssembler a;
    media::SliceJoiner j;
    std::uint32_t next_id = 0;

    FakeDriver bad;
    bad.frame = random_bytes(kEnd4, 80);
    bad.steps = {{LockStatus::Ok, kEnd1, 1, false}, {LockStatus::Error}};
    const Result r = run(bad, params(4));
    EXPECT_FALSE(r.outcome.completed);
    ASSERT_EQ(r.chunks.size(), 1u);
    EXPECT_FALSE(r.chunks[0].chunk.last);
    EXPECT_TRUE(through_network(r.chunks, next_id, a, j).empty());

    FakeDriver good;
    good.frame = random_bytes(kEnd4, 81);
    good.steps = {{LockStatus::Ok, kEnd2, 2, false}, {LockStatus::Ok, kEnd4, 4, true}};
    const auto frames = through_network(run(good, params(4)).chunks, next_id, a, j);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].data, good.frame);
    EXPECT_EQ(j.take_lost(), 1u);  // El cuadro roto cuenta como perdido (el cliente pedirá recuperación).
}

// El codificador se cierra mientras se sondea: se sale sin entregar el trozo final.
TEST(Subframe, StopsWhenEncoderShutsDown) {
    FakeDriver d;
    d.frame = random_bytes(kEnd4, 90);
    d.steps = {{LockStatus::Ok, kEnd1, 1, false}};
    const Result r = run(d, params(4), 3);
    EXPECT_FALSE(r.outcome.completed);
    EXPECT_EQ(d.blocking_locks, 0);
    for (const auto& e : r.chunks) EXPECT_FALSE(e.chunk.last);
}
