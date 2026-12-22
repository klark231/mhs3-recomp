#include "loader/crash.h"

#include <dirent.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "loader/imports.h"

namespace {

constexpr size_t kAltStack = 256 * 1024;

bool readable(uint64_t addr) {
    // msync falla con ENOMEM si la página no está mapeada.
    return addr && msync(reinterpret_cast<void*>(addr & ~uint64_t{0xFFF}), 4096, MS_ASYNC) == 0;
}

timespec g_start;

double elapsed() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - g_start.tv_sec) + (now.tv_nsec - g_start.tv_nsec) / 1e9;
}

std::atomic<uint64_t> g_watch_page{0};  // DEPURACIÓN: página vigilada por watch_writes

// PROBE (watch_reads): the ranges, their pages, and what touched them (filled by the handler, logged by a thread)
struct ReadRange {
    uint64_t lo = 0, hi = 0, page = 0, pages = 0;
    const char* what = "";
};
ReadRange g_reads[4];
std::atomic<int> g_read_count{0};
std::atomic<bool> g_reads_on{false};
struct ReadHit {
    std::atomic<uint64_t> pc{0};
    uint64_t lr = 0, addr = 0;
    int range = 0;
};
constexpr int kReadHits = 64;
ReadHit g_read_hits[kReadHits];

// From the handler: true if it was one of ours (the page is opened again and the instruction repeats)
bool read_probe_fault(siginfo_t* info, ucontext_t* uc) {
    if (!g_reads_on.load(std::memory_order_acquire)) return false;
    const uint64_t a = reinterpret_cast<uint64_t>(info->si_addr);
    for (int r = 0; r < g_read_count.load(); r++) {
        const ReadRange& rr = g_reads[r];
        if (a < rr.page || a >= rr.page + rr.pages) continue;
        if (a >= rr.lo && a < rr.hi) {
            const uint64_t pc = uc->uc_mcontext.pc;
            for (int k = 0; k < kReadHits; k++) {
                uint64_t expected = 0;
                if (g_read_hits[k].pc.load() == pc) break;
                if (g_read_hits[k].pc.compare_exchange_strong(expected, pc)) {
                    g_read_hits[k].lr = uc->uc_mcontext.regs[30], g_read_hits[k].addr = a, g_read_hits[k].range = r;
                    break;
                }
            }
        }
        mprotect(reinterpret_cast<void*>(rr.page), rr.pages, PROT_READ | PROT_WRITE);
        return true;
    }
    return false;
}

// SIGUSR2 = instantánea del watchdog: se vuelca y el juego sigue. Una escritura vigilada también se
// vuelca y sigue (se desprotege la página y la instrucción se repite). El resto, crash: se vuelca y se sale.
void on_crash(int sig, siginfo_t* info, void* ctx) {
    if (sig == SIGSEGV && read_probe_fault(info, static_cast<ucontext_t*>(ctx))) return;
    auto& mc = static_cast<ucontext_t*>(ctx)->uc_mcontext;
    FILE* out = stdout;
    const uint64_t page = reinterpret_cast<uint64_t>(info->si_addr) & ~uint64_t{0xFFF};
    uint64_t expected = page;
    const bool watched = sig == SIGSEGV && page && g_watch_page.compare_exchange_strong(expected, 0);
    if (watched) {
        mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE);
        fprintf(out, "\n=== ACCESO VIGILADO a %p a los %.1f s\n", info->si_addr, elapsed());
    }
    bool snapshot = sig == SIGUSR2 || watched;
    if (sig == SIGUSR2)
        fprintf(out, "\n=== INSTANTÁNEA a los %.1f s\n", elapsed());
    else if (!watched)
        fprintf(out, "\n=== CRASH a los %.1f s: %s, dirección %p\n", elapsed(), strsignal(sig), info->si_addr);
    char thread_name[32] = "?";
    pthread_getname_np(pthread_self(), thread_name, sizeof thread_name);
    fprintf(out, "hilo '%s' (tid %d)\n", thread_name, gettid());
    fprintf(out, "pc %s\nlr %s\n", describe_addr(mc.pc).c_str(), describe_addr(mc.regs[30]).c_str());
    for (int r = 0; r < 29; r++) fprintf(out, "x%-2d %016llx%s", r, mc.regs[r], r % 4 == 3 ? "\n" : "  ");
    fprintf(out, "\nfp  %016llx  sp  %016llx\n", mc.regs[29], mc.sp);
    dump_recent_stubs(out);
    // What the registers point to (the first 48 bytes, each 8-byte word as an address when it is one): an object's
    // vtable, a list's links. Only readable addresses, each once.
    if (!snapshot) {
        fprintf(out, "Memoria a la que apuntan los registros:\n");
        uint64_t seen[29] = {};
        for (int r = 0; r < 29; r++) {
            const uint64_t a = mc.regs[r] & ~uint64_t{7};
            bool dup = false;
            for (int k = 0; k < r; k++) dup |= seen[k] == a;
            seen[r] = a;
            if (dup || a < 0x10000 || !readable(a) || !readable(a + 40)) continue;
            const auto* w = reinterpret_cast<const uint64_t*>(a);
            fprintf(out, "  x%-2d %016llx:", r, static_cast<unsigned long long>(a));
            for (int k = 0; k < 6; k++) fprintf(out, " %s", describe_addr(w[k]).c_str());
            fprintf(out, "\n");
        }
    }
    fprintf(out, "Backtrace (cadena de x29):\n");
    uint64_t fp = mc.regs[29];
    for (int depth = 0; depth < 24 && fp && !(fp & 7) && readable(fp); depth++) {
        auto* frame = reinterpret_cast<uint64_t*>(fp);
        if (!frame[1]) break;
        // (return addresses saved by the game carry pointer-authentication bits above the address: stripped with
        // xpaclri, a hint that is a plain no-op on CPUs without pointer authentication, so they read as main+offset;
        // Persona 3 Reload signs them)
        register uint64_t lr asm("x30") = frame[1];
        asm volatile("hint #7" : "+r"(lr));
        const uint64_t ret = lr;
        fprintf(out, "  #%-2d %s\n", depth, describe_addr(ret).c_str());
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    fflush(out);
    // Unreal's hang detector (FHeartBeatThread) ends the game on purpose when the game thread stops answering: a write
    // to address 3 (code 0xE0000002 in w9). The thread that crashed is only the messenger, so every thread of the
    // process is dumped too (each in its own handler, as the watchdog's snapshots), to show what the game thread was
    // stuck on.
    if (!snapshot && sig == SIGSEGV && reinterpret_cast<uintptr_t>(info->si_addr) == 3) {
        fprintf(out, "=== Unreal's hang detector: every thread follows ===\n");
        fflush(out);
        if (DIR* dir = opendir("/proc/self/task")) {
            const pid_t self = gettid();
            while (dirent* e = readdir(dir)) {
                const pid_t tid = atoi(e->d_name);
                if (tid <= 0 || tid == self) continue;
                syscall(SYS_tgkill, getpid(), tid, SIGUSR2);
                usleep(40'000);
            }
            closedir(dir);
        }
        usleep(200'000);
    }
    if (!snapshot) {
        if (g_crash_log_drain) g_crash_log_drain();
        _exit(128 + sig);
    }
}

}  // namespace

void (*g_crash_log_drain)() = nullptr;

void install_thread_altstack() {
    stack_t ss{};
    ss.ss_sp = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ss.ss_size = kAltStack;
    sigaltstack(&ss, nullptr);
}

void watch_writes(uint64_t addr) {
    const uint64_t page = addr & ~uint64_t{0xFFF};
    if (mprotect(reinterpret_cast<void*>(page), 4096, PROT_NONE) == 0) {  // lecturas y escrituras
        g_watch_page = page;
        fprintf(stdout, "vigilando escrituras en la página %#llx\n", static_cast<unsigned long long>(page));
    } else {
        fprintf(stdout, "no puedo vigilar %#llx\n", static_cast<unsigned long long>(page));
    }
}

void watch_reads(uint64_t lo, uint64_t hi, const char* what, int seconds) {
    const int n = g_read_count.load();
    if (n >= 4 || hi <= lo) return;
    const uint64_t page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    ReadRange& r = g_reads[n];
    r.lo = lo, r.hi = hi, r.what = what;
    r.page = lo & ~(page_size - 1);
    r.pages = ((hi + page_size - 1) & ~(page_size - 1)) - r.page;
    g_read_count.store(n + 1);
    printf("[read probe] watching %s (%#llx..%#llx) for %d s\n", what, static_cast<unsigned long long>(lo),
           static_cast<unsigned long long>(hi), seconds);
    if (n > 0) return;  // (one thread for all)
    g_reads_on.store(true, std::memory_order_release);
    std::thread([seconds] {
        timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        bool logged[kReadHits] = {};
        for (int tick = 0;; tick++) {
            for (int r = 0; r < g_read_count.load(); r++)
                mprotect(reinterpret_cast<void*>(g_reads[r].page), g_reads[r].pages, PROT_NONE);
            usleep(1000);
            for (int k = 0; k < kReadHits; k++) {
                const uint64_t pc = g_read_hits[k].pc.load();
                if (!pc || logged[k]) continue;
                logged[k] = true;
                const ReadHit& h = g_read_hits[k];
                printf("[read probe] %s+%#llx by %s (caller %s)\n", g_reads[h.range].what,
                       static_cast<unsigned long long>(h.addr - g_reads[h.range].lo), describe_addr(pc).c_str(),
                       describe_addr(h.lr).c_str());
            }
            timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - t0.tv_sec >= seconds) break;
        }
        g_reads_on.store(false, std::memory_order_release);
        for (int r = 0; r < g_read_count.load(); r++)
            mprotect(reinterpret_cast<void*>(g_reads[r].page), g_reads[r].pages, PROT_READ | PROT_WRITE);
        printf("[read probe] done\n");
    }).detach();
}

void install_crash_handler() {
    clock_gettime(CLOCK_MONOTONIC, &g_start);
    install_thread_altstack();
    struct sigaction sa{};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    // SIGUSR1 no sirve para el watchdog: en una app ART lo tiene bloqueado en todos los hilos.
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT, SIGUSR2}) sigaction(sig, &sa, nullptr);
}
