// Crash handling and safe mode. See include/berry/crash.h.
//
// The handler is async-signal-safe: it only calls open/read/lseek/ftruncate/
// write/close and the backtrace(3) unwinder, never malloc, stdio, getenv or the
// logger. Both file paths and the last log line are frozen snapshots taken
// outside the handler. The startup counter is a small file the handler
// increments before the report, so the next boot can detect the crash.
#include "berry/crash.h"
#include "berry/logger.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

#if defined(__GLIBC__) || defined(__linux__)
#include <execinfo.h>
#endif

namespace Berry {

namespace {

std::atomic<bool> g_installed{false};
std::atomic<bool> g_safeMode{false};
std::string g_reportPath;
/// Fixed copies of the two paths the handler touches. They are filled in
/// InstallCrashHandler(), before any signal action exists, so the handler never
/// calls getenv() or constructs a std::string.
char g_reportPathBuf[512] = {0};
char g_counterPathBuf[512] = {0};
stack_t g_oldStack{};
struct sigaction g_oldActions[6];
int g_signalCount = 0;
const int kSignals[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGSYS};

std::string DefaultReportPath() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  return std::string(tmp) + "/berry_crash_report.txt";
}

std::string CounterPath() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  return std::string(tmp) + "/berry_startup_count";
}

/// Copies `src` into `dst`, truncating with a terminator instead of
/// overflowing. Called only outside the signal handler.
void CopyPath(char* dst, size_t cap, const std::string& src) {
  if (!dst || cap == 0) return;
  const size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
  memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

/// Writes exactly `n` bytes, retrying EINTR. Async-signal-safe.
void SafeWriteN(int fd, const char* s, size_t n) {
  if (fd < 0 || !s) return;
  while (n > 0) {
    ssize_t r = write(fd, s, n);
    if (r < 0) {
      if (errno == EINTR) continue;
      return;
    }
    if (r == 0) return;
    s += r;
    n -= (size_t)r;
  }
}

void SafeWrite(int fd, const char* s) {
  if (fd < 0 || !s) return;
  SafeWriteN(fd, s, strlen(s));
}

/// Decimal and hex formatting without stdio (snprintf is not specified to be
/// async-signal-safe). Both write straight to `fd`.
void WriteDec(int fd, unsigned long long v) {
  char buf[24];
  size_t i = sizeof buf;
  do {
    buf[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v != 0);
  SafeWriteN(fd, buf + i, sizeof buf - i);
}

void WriteHex(int fd, unsigned long long v) {
  static const char kHex[] = "0123456789abcdef";
  char digits[16];
  size_t n = 0;
  do {
    digits[n++] = kHex[v & 0xf];
    v >>= 4;
  } while (v != 0);
  SafeWrite(fd, "0x");
  char out[16];
  for (size_t i = 0; i < n; ++i) out[i] = digits[n - 1 - i];
  SafeWriteN(fd, out, n);
}

unsigned long long ParseDec(const char* s, size_t n) {
  unsigned long long v = 0;
  for (size_t i = 0; i < n; ++i) {
    if (s[i] < '0' || s[i] > '9') break;
    v = v * 10 + (unsigned long long)(s[i] - '0');
    if (v > 1000000000ULL) break;   // a corrupt counter must not wrap
  }
  return v;
}

const char* SignalName(int sig) {
  switch (sig) {
    case SIGSEGV: return "SIGSEGV (segmentation fault)";
    case SIGBUS:  return "SIGBUS (bus error)";
    case SIGABRT: return "SIGABRT (abort)";
    case SIGILL:  return "SIGILL (illegal instruction)";
    case SIGFPE:  return "SIGFPE (arithmetic fault)";
    case SIGSYS:  return "SIGSYS (bad system call)";
    default:      return "signal";
  }
}

void SignalHandler(int sig, siginfo_t* info, void*) {
  // 1. Bump the consecutive-crash counter first, so even a crash inside the
  //    report path is recorded. Every call below is async-signal-safe: open,
  //    read, lseek, ftruncate, write, close, and fixed-buffer arithmetic only.
  {
    int fd = open(g_counterPathBuf, O_RDWR | O_CREAT, 0600);
    if (fd >= 0) {
      char buf[24] = {0};
      ssize_t n = read(fd, buf, sizeof buf - 1);
      const unsigned long long count = n > 0 ? ParseDec(buf, (size_t)n) : 0;
      lseek(fd, 0, SEEK_SET);
      ftruncate(fd, 0);
      WriteDec(fd, count + 1);
      close(fd);
    }
  }

  int fd = open(g_reportPathBuf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd >= 0) {
    SafeWrite(fd, "BerryAPI crash: ");
    SafeWrite(fd, SignalName(sig));
    SafeWrite(fd, "\n");
    if (info) {
      SafeWrite(fd, "fault address: ");
      WriteHex(fd, (unsigned long long)(uintptr_t)info->si_addr);
      SafeWrite(fd, "\n");
    }
// backtrace(3) is a glibc facility. On Android it is only declared from API 33,
// while the on-device build targets API 24, so the symbol would be undeclared
// there. Detect availability rather than assuming __linux__ implies glibc: when
// it is absent the report still carries the signal, the fault address and the
// last log line.
#if defined(__GLIBC__) || (defined(__linux__) && !defined(__ANDROID__)) || \
    (defined(__ANDROID__) && defined(__ANDROID_API__) && __ANDROID_API__ >= 33)
    void* frames[64];
    int got = backtrace(frames, 64);
    backtrace_symbols_fd(frames, got, fd);
#endif
    // The last log line, from a fixed snapshot: no lock and no allocation, so
    // a crash inside the logger cannot deadlock the handler.
    char last[512] = {0};
    Log::CopyLastMessageSignalSafe(last, sizeof last);
    SafeWrite(fd, "last log: ");
    SafeWrite(fd, last);
    SafeWrite(fd, "\n");
    close(fd);
  }

  // Restore the default and re-raise so the process dies with the usual status
  // (a debugger and the OS crash reporter still see the original signal).
  signal(sig, SIG_DFL);
  raise(sig);
}

}  // namespace

bool InstallCrashHandler(const CrashHandlerConfig& cfg) {
  if (g_installed.load()) return true;
  g_reportPath = cfg.reportPath.empty() ? DefaultReportPath() : cfg.reportPath;
  // Freeze the paths the handler will use. getenv()/std::string are not
  // async-signal-safe, so they must run here, not inside SignalHandler.
  CopyPath(g_reportPathBuf, sizeof g_reportPathBuf, g_reportPath);
  CopyPath(g_counterPathBuf, sizeof g_counterPathBuf, CounterPath());

  // An alternate signal stack so a stack-overflow SIGSEGV (where the normal
  // stack is unusable) can still run the handler. A fixed 64 KiB: SIGSTKSZ is
  // not a compile-time constant on modern glibc.
  static char altStack[64 * 1024];
  stack_t ss{};
  ss.ss_sp = altStack;
  ss.ss_size = sizeof altStack;
  if (sigaltstack(&ss, &g_oldStack) != 0) return false;

  struct sigaction sa{};
  sa.sa_sigaction = SignalHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  g_signalCount = 0;
  for (int s : kSignals) {
    if (sigaction(s, &sa, &g_oldActions[g_signalCount]) == 0) {
      ++g_signalCount;
    }
  }
  g_installed.store(true);
  return true;
}

const std::string& CrashReportPath() { return g_reportPath; }

bool CrashHandlerInstalled() { return g_installed.load(); }

int BeginStartup() {
  const std::string cp = CounterPath();
  int count = 0;
  FILE* f = fopen(cp.c_str(), "r");
  if (f) {
    if (fscanf(f, "%d", &count) != 1) count = 0;
    fclose(f);
  }
  // Start the new run's counter at the previous value; MarkStartupHealthy
  // clears it. A crash before that increments it again.
  return count;
}

void MarkStartupHealthy() {
  const std::string cp = CounterPath();
  int fd = open(cp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd >= 0) {
    ssize_t wr = write(fd, "0", 1);
    (void)wr;
    close(fd);
  }
}

bool SafeModeForced() { return g_safeMode.load(); }
void ForceSafeMode(bool on) { g_safeMode.store(on); }

}  // namespace Berry
