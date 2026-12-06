// The HOURS widget's data. Every few minutes a worker runs the command from config.json
// ("hours": { "command": ... }), which prints one JSON object, and publishes what it says.
// The command is any local program; nothing here knows how the hours are counted.
//
//   { "projects": [ { "name": "...", "label": "...", "today": 1.5, "week": 6.6, "week_low": 5.4,
//                     "week_high": 9.5, "month": 30.9, "target": 20 } ],
//     "total": { "today": 1.5, "week": 13.9, "month": 58.8 },
//     "timer": { "name": "...", "minutes": 42, "note": "..." } }      (timer: null when none runs)
//
// Hours are decimal; "label" (optional) is a shorter name for the row; "target" is hours a week, or
// null. An { "error": "..." } object is shown as is.
#include "pixelbar.h"

#include <algorithm>
#include <mutex>
#include <thread>

namespace {

std::mutex g_mu;
HoursState g_published;
HWND g_hwnd = nullptr;
HANDLE g_kick = nullptr;

// Runs a command line with no window, at below-normal priority, and returns what it printed.
bool RunCapture(const std::wstring& command, std::string& out, int64_t timeoutMs) {
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) return false;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW si{sizeof si};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = nul;
  si.hStdInput = nul;
  PROCESS_INFORMATION pi{};
  std::wstring line = command;  // CreateProcessW may write into it
  BOOL started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                                CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
  CloseHandle(wr);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!started) {
    CloseHandle(rd);
    return false;
  }
  const int64_t deadline = NowMs() + timeoutMs;
  char buf[4096];
  auto drain = [&] {
    DWORD avail = 0, n = 0;
    while (out.size() < (1u << 20) && PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
           ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n)
      out.append(buf, n);
  };
  for (;;) {
    drain();
    if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
      drain();
      break;
    }
    if (NowMs() > deadline || out.size() >= (1u << 20)) {
      TerminateProcess(pi.hProcess, 1);
      break;
    }
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  CloseHandle(rd);
  return !out.empty();
}

void Parse(std::string_view text, HoursState& st) {
  JVal j;
  if (!JParse(text, j) || !j.isObj()) {
    st.error = "THE COMMAND DID NOT PRINT JSON";
    return;
  }
  if (!j["error"].str().empty()) {
    st.error = OneLine(j["error"].str(), 80);
    return;
  }
  for (const JVal& p : j["projects"].a) {
    HoursProject h;
    h.name = std::string(p["label"].str());  // a short name for the column, when the tracker has one
    if (h.name.empty()) h.name = std::string(p["name"].str());
    if (h.name.empty()) h.name = std::string(p["id"].str());
    h.today = (float)p["today"].num();
    h.week = (float)p["week"].num();
    h.weekLow = (float)p["week_low"].num(h.week);
    h.weekHigh = (float)p["week_high"].num(h.week);
    h.month = (float)p["month"].num();
    h.target = (float)p["target"].num();
    st.projects.push_back(std::move(h));
    if (st.projects.size() >= 12) break;
  }
  const JVal& total = j["total"];
  for (const HoursProject& h : st.projects) st.today += h.today, st.week += h.week, st.month += h.month;
  st.today = (float)total["today"].num(st.today);
  st.week = (float)total["week"].num(st.week);
  st.month = (float)total["month"].num(st.month);
  const JVal& timer = j["timer"];
  if (timer.isObj()) {
    st.timer = true;
    st.timerName = std::string(timer["name"].str());
    st.timerNote = OneLine(timer["note"].str(), 60);
    st.timerMinutes = (int)timer["minutes"].num();
  }
  st.ok = true;
}

void Run() {
  for (;;) {
    Config cfg = ConfigCopy();
    bool shown = std::find(cfg.sections.begin(), cfg.sections.end(), "hours") != cfg.sections.end();
    HoursState st;
    st.configured = !cfg.hoursCommand.empty();
    DWORD wait = 5000;  // not in use: just watch for the config to change
    if (shown && st.configured) {
      std::string text;
      if (RunCapture(Widen(cfg.hoursCommand), text, 120000)) {
        size_t a = text.find('{'), b = text.rfind('}');
        Parse(a != std::string::npos && b != std::string::npos && b > a ? std::string_view(text).substr(a, b - a + 1)
                                                                        : std::string_view(text),
              st);
      } else {
        st.error = "THE COMMAND DID NOT RUN";
      }
      st.fetchedAt = NowMs();
      if (!st.ok) DebugLog("hours: " + st.error);
      wait = (DWORD)std::clamp(cfg.hoursMinutes, 1, 60) * 60000;
    }
    {
      std::lock_guard lk(g_mu);
      // A run that failed keeps the last good numbers on screen rather than blanking them.
      if (!(shown && st.configured && !st.ok && g_published.ok)) g_published = std::move(st);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_PB_REFRESH, 0, 0);
    WaitForSingleObject(g_kick, wait);
  }
}

}  // namespace

void HoursStart(HWND notify) {
  g_hwnd = notify;
  g_kick = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::thread(Run).detach();
}

HoursState HoursSnapshot() {
  std::lock_guard lk(g_mu);
  return g_published;
}

void HoursKick() {
  if (g_kick) SetEvent(g_kick);
}
