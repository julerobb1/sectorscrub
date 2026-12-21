#include "interrupt.hpp"

#include <atomic>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#endif

namespace ss {
namespace {

std::atomic<bool> g_interrupted{false};

#ifdef _WIN32
BOOL WINAPI console_handler(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
    g_interrupted.store(true);
    return TRUE;
  }
  return FALSE;
}
#else
void signal_handler(int) {
  g_interrupted.store(true);
}
#endif

}  // namespace

void install_interrupt_handler() {
#ifdef _WIN32
  SetConsoleCtrlHandler(console_handler, TRUE);
#else
  struct sigaction sa {};
  sa.sa_handler = signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
#endif
}

bool interrupted() {
  return g_interrupted.load();
}

void request_interrupt() {
  g_interrupted.store(true);
}

void clear_interrupt() {
  g_interrupted.store(false);
}

}  // namespace ss
