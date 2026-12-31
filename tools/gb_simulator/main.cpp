#include "gb_simulator.h"
#include "reactor/event_loop.h"

#include <csignal>
#include <cstdio>
#include <string>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <unistd.h>

namespace {

void PrintUsage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --server-ip <ip>         SIP server IP (default 127.0.0.1)\n"
                 "  --server-port <port>     SIP server UDP port (default 5060)\n"
                 "  --server-id <id>         SIP server 20-digit ID\n"
                 "  --realm <realm>          SIP domain/realm (default 3402000000)\n"
                 "  --device-id <id>         20-digit GB28181 DeviceID\n"
                 "  --password <pwd>         SIP Digest password (local test only)\n"
                 "  --ps-file <path>         Input MPEG-PS file path\n"
                 "  --fps <1..120>           Video frame rate (default 25)\n"
                 "  --start-seq <0..65535>   Initial RTP seq (default 0)\n"
                 "  --reorder <0..100>       Deterministic reorder percentage (default 0)\n"
                 "  --loss <0..100>          Deterministic loss percentage (default 0)\n"
                 "  --seed <uint32>          Fixed PRNG seed (default 42)\n"
                 "  --keepalive-ms <ms>      Keepalive interval in ms (default 30000)\n"
                 "  --no-rtp                 Reply 200 OK to INVITE but send no RTP (504 test)\n"
                 "  --stop-after-ms <ms>     Stop sending RTP after N ms (upstream timeout test)\n"
                 "  --channels <1..256>      Multi-channel NVR Catalog mode "
                 "(default 1: v1 single-channel, no Catalog)\n"
                 "  --tcp-framing <mode>     TCP Passive RFC 4571 framing: normal|coalesce|split (default normal)\n",
                 prog);
}

} // namespace

int main(int argc, char** argv) {
    gb28181::GbSimulatorConfig cfg;
    bool show_help = false;
    std::string err;
    if (!gb28181::ParseSimulatorCliArgs(argc, argv, cfg, show_help, err)) {
        std::fprintf(stderr, "level=error event=cli_error detail=\"%s\"\n", err.c_str());
        PrintUsage(argv[0]);
        return 2;
    }
    if (show_help) {
        PrintUsage(argv[0]);
        return 0;
    }

    std::signal(SIGPIPE, SIG_IGN);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::sigprocmask(SIG_BLOCK, &mask, nullptr) != 0) {
        std::fprintf(stderr, "level=error event=sigprocmask_failed\n");
        return 1;
    }
    const int sig_fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd < 0) {
        std::fprintf(stderr, "level=error event=signalfd_failed\n");
        return 1;
    }

    gb28181::EventLoop loop;
    gb28181::GbSimulator sim(loop, cfg);
    if (!sim.Start(&err)) {
        std::fprintf(stderr, "level=error event=simulator_start_failed detail=\"%s\"\n", err.c_str());
        ::close(sig_fd);
        return 1;
    }

    if (!loop.AddFd(sig_fd, EPOLLIN, [&](uint32_t) {
            signalfd_siginfo info{};
            while (::read(sig_fd, &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info))) {
                std::fprintf(stderr, "level=info event=signal_received signo=%u\n", info.ssi_signo);
                std::fflush(stderr);
            }
            sim.Stop();
            loop.Quit();
        })) {
        std::fprintf(stderr, "level=error event=signalfd_register_failed\n");
        sim.Stop();
        ::close(sig_fd);
        return 1;
    }

    loop.Run();

    loop.DelFd(sig_fd);
    ::close(sig_fd);
    sim.Stop();
    return 0;
}
