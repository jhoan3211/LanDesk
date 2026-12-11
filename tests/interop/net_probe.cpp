// Sonda de red contra un host LanCast real: compara ritmos de envío (pacing) en la LAN de verdad.
//
//   lancast-net-probe <IP> <puerto> <carpeta de datos> [segundos por modo] [Mbps de bitrate]
//
// Solo mira: no manda teclado, ratón, texto ni portapapeles (el otro PC puede estar en uso). Si el host pide PIN,
// imprime "NEED_PIN" y espera el archivo <carpeta>\pin.txt con los 6 dígitos; el emparejamiento queda guardado en
// la carpeta y las siguientes corridas no lo piden.
// Para cada ritmo (sin ritmo, 2000, 1000 y 500 Mbps; dos rondas intercaladas) pide un cuadro clave cada 250 ms (el
// caso de ráfaga) e imprime la pérdida de paquetes, los cuadros reparados con FEC, los perdidos y el tiempo de red
// (bitstream listo en el host -> cuadro completo aquí) de los cuadros clave y del resto.

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include "lancast/client/client_session.hpp"
#include "lancast/core/encoding.hpp"
#include "lancast/core/settings.hpp"
#include "lancast/platform/crypto.hpp"
#include "lancast/platform/d3d.hpp"
#include "lancast/platform/mf_codec.hpp"
#include "lancast/platform/net.hpp"
#include "lancast/platform/system.hpp"

using namespace lancast;

namespace {

void say(const std::string& line) {
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

std::string pacing_name(std::uint32_t mbps) {
    if (mbps == 0) return "automático";
    if (mbps >= kPacingUnlimited) return "sin ritmo";
    return std::format("{} Mbps", mbps);
}

struct Result {
    std::uint32_t pacing = 0;
    double loss_pct = 0;
    std::uint64_t fec_recovered = 0;
    std::uint64_t frames_lost = 0;
    std::uint64_t keyframe_requests = 0;
    std::size_t keyframes = 0;
    std::size_t frames = 0;
    double key_kb = 0;
    double key_net_avg = 0;
    double key_net_max = 0;
    double other_net_avg = 0;
    double mbps = 0;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "uso: lancast-net-probe <IP> <puerto> <carpeta> [segundos por modo] [Mbps]\n");
        return 2;
    }
    SetConsoleOutputCP(CP_UTF8);
    const std::filesystem::path dir = argv[3];
    const int seconds = argc > 4 ? std::max(2, std::stoi(argv[4])) : 8;
    const std::uint32_t bitrate_mbps = argc > 5 ? static_cast<std::uint32_t>(std::stoi(argv[5])) : 150;
    std::filesystem::create_directories(dir);
    SetEnvironmentVariableW(L"LANCAST_DATA_DIR", dir.c_str());
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    net::WinsockScope winsock;
    mf::MfScope mf;

    // Identidad fija de la sonda (guardada en la carpeta): así el emparejamiento sirve para las siguientes corridas.
    AppSettings s;
    const std::filesystem::path id_file = dir / "probe-id.txt";
    {
        std::ifstream in(id_file);
        std::getline(in, s.device_id);
    }
    if (s.device_id.size() != 32) {
        std::array<std::uint8_t, 16> id{};
        crypto::random_bytes(id);
        s.device_id = to_hex(id);
        std::ofstream(id_file) << s.device_id;
    }
    s.device_name = "Sonda de red";
    s.client.receive_folder = (dir / "recibidos").string();

    proto::ClientCaps caps;
    caps.client_name = "Sonda de red";
    caps.decoders = {Codec::H264, Codec::Hevc};
    caps.display_width = 2560;
    caps.display_height = 1440;
    caps.display_refresh = 60;
    proto::StreamConfig cfg;
    cfg.monitor_id = 1;
    cfg.max_width = 2560;
    cfg.max_height = 1440;
    cfg.fps = 60;
    cfg.bitrate_kbps = bitrate_mbps * 1000;
    cfg.auto_bitrate = false;
    cfg.fec_percent = 15;
    cfg.audio = false;
    cfg.adaptive = false;
    cfg.pacing_mbps = kPacingUnlimited;

    const auto ep = net::Endpoint::parse(argv[1], static_cast<std::uint16_t>(std::stoi(argv[2])));
    if (!ep) {
        say("ERROR dirección inválida");
        return 2;
    }
    client::ClientSession session(s);
    session.connect(*ep, caps, cfg);

    std::uint64_t deadline = GetTickCount64() + 30000;
    bool pin_asked = false;
    while (session.state() != client::State::Connected && GetTickCount64() < deadline) {
        if (session.state() == client::State::NeedPin && !pin_asked) {
            pin_asked = true;
            say("NEED_PIN (escribe los 6 dígitos en " + (dir / "pin.txt").string() + ")");
            std::filesystem::remove(dir / "pin.txt");
            const std::uint64_t pin_deadline = GetTickCount64() + 600000;
            std::string pin;
            while (GetTickCount64() < pin_deadline) {
                std::ifstream in(dir / "pin.txt");
                if (std::getline(in, pin) && pin.size() >= 6) break;
                Sleep(200);
            }
            if (pin.size() < 6) {
                say("ERROR no llegó el PIN");
                return 3;
            }
            session.submit_pin(pin.substr(0, 6));
            deadline = GetTickCount64() + 30000;
        }
        if (session.state() == client::State::Failed || session.state() == client::State::Closed) {
            say("ERROR " + session.message());
            return 4;
        }
        Sleep(20);
    }
    if (session.state() != client::State::Connected) {
        say("ERROR no conectó: " + session.message());
        return 4;
    }
    for (int i = 0; i < 100 && !session.host_info(); ++i) Sleep(20);
    if (const auto info = session.host_info()) say("CONECTADO a " + info->host_name);

    const auto drain = [&] {
        for (auto& f : session.take_frames(0)) {
            session.report_presented(f.frame.info, f.arrival_us, 0, 0, f.frame.data.size());
        }
    };
    for (int i = 0; i < 100 && !session.stream(0); ++i) {
        drain();
        Sleep(20);
    }
    if (const auto st = session.stream(0)) {
        say(std::format("STREAM {}x{} @{} · {} Mbps · FEC {}% · un cuadro clave cada 250 ms · {} s por modo",
                        st->width, st->height, st->fps, bitrate_mbps, cfg.fec_percent,
                        seconds));
    }

    const std::uint32_t modes[] = {kPacingUnlimited, 2000, 1000, 500};
    std::vector<Result> results;
    for (int round = 0; round < 2; ++round) {
        for (const std::uint32_t pacing : modes) {
            cfg.pacing_mbps = pacing;
            session.request_stream(cfg);
            const std::uint64_t settle = GetTickCount64() + 1500;
            while (GetTickCount64() < settle) {
                WaitForSingleObject(session.frame_event(0), 20);
                drain();
            }
            const client::Stats before = session.stats();
            const std::uint64_t start_us = gpu::now_us();
            const std::uint64_t until = GetTickCount64() + static_cast<std::uint64_t>(seconds) * 1000;
            std::uint64_t next_key = 0;
            while (GetTickCount64() < until) {
                if (GetTickCount64() >= next_key) {
                    session.request_keyframe(0);
                    next_key = GetTickCount64() + 250;
                }
                WaitForSingleObject(session.frame_event(0), 10);
                drain();
            }
            drain();
            const std::uint64_t end_us = gpu::now_us();
            const client::Stats after = session.stats();

            Result r;
            r.pacing = pacing;
            r.frames_lost = after.frames_lost - before.frames_lost;
            r.fec_recovered = after.frames_recovered - before.frames_recovered;
            r.keyframe_requests = after.keyframe_requests - before.keyframe_requests;
            double loss_sum = 0;
            double mbps_sum = 0;
            int samples = 0;
            for (const auto& n : session.net_history()) {
                if (n.time_us < start_us || n.time_us > end_us) continue;
                loss_sum += n.loss_pct;
                mbps_sum += n.mbps;
                ++samples;
            }
            r.loss_pct = samples ? loss_sum / samples : 0;
            r.mbps = samples ? mbps_sum / samples : 0;
            double key_net = 0, key_bytes = 0, other_net = 0;
            std::size_t others = 0;
            for (const auto& f : session.frame_history()) {
                if (f.time_us < start_us || f.time_us > end_us) continue;
                ++r.frames;
                if (f.keyframe) {
                    ++r.keyframes;
                    key_net += f.network_ms;
                    key_bytes += f.bytes;
                    r.key_net_max = std::max<double>(r.key_net_max, f.network_ms);
                } else {
                    ++others;
                    other_net += f.network_ms;
                }
            }
            r.key_net_avg = r.keyframes ? key_net / static_cast<double>(r.keyframes) : 0;
            r.key_kb = r.keyframes ? key_bytes / static_cast<double>(r.keyframes) / 1024 : 0;
            r.other_net_avg = others ? other_net / static_cast<double>(others) : 0;
            results.push_back(r);
            say(std::format("RONDA {} · {:<10} · pérdida {:.3f}% · reparados FEC {} · perdidos {} · pedidos de clave {} · "
                            "{} cuadros ({} clave, {:.0f} KB) · red clave {:.2f} ms (máx {:.2f}) · red resto {:.2f} ms · {:.0f} Mbps",
                            round + 1, pacing_name(pacing), r.loss_pct, r.fec_recovered, r.frames_lost,
                            r.keyframe_requests, r.frames, r.keyframes, r.key_kb, r.key_net_avg, r.key_net_max,
                            r.other_net_avg, r.mbps));
        }
    }

    say("RESUMEN (promedio de las dos rondas)");
    for (const std::uint32_t pacing : modes) {
        Result t;
        int n = 0;
        for (const auto& r : results) {
            if (r.pacing != pacing) continue;
            ++n;
            t.loss_pct += r.loss_pct;
            t.fec_recovered += r.fec_recovered;
            t.frames_lost += r.frames_lost;
            t.key_net_avg += r.key_net_avg;
            t.key_net_max = std::max(t.key_net_max, r.key_net_max);
            t.other_net_avg += r.other_net_avg;
            t.key_kb += r.key_kb;
        }
        if (n == 0) continue;
        say(std::format("{:<10} · pérdida {:.3f}% · reparados FEC {} · perdidos {} · clave {:.0f} KB: red {:.2f} ms (máx {:.2f}) · resto {:.2f} ms",
                        pacing_name(pacing), t.loss_pct / n, t.fec_recovered, t.frames_lost, t.key_kb / n,
                        t.key_net_avg / n, t.key_net_max, t.other_net_avg / n));
    }

    session.disconnect();
    CoUninitialize();
    std::fflush(stdout);
    std::_Exit(0);
}
