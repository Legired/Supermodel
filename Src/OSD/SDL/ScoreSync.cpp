/**
 ** Supermodel
 ** A Sega Model 3 Arcade Emulator.
 ** Copyright 2003-2026 The Supermodel Team
 **
 ** This file is part of Supermodel.
 **
 ** Supermodel is free software: you can redistribute it and/or modify it under
 ** the terms of the GNU General Public License as published by the Free
 ** Software Foundation, either version 3 of the License, or (at your option)
 ** any later version.
 **
 ** Supermodel is distributed in the hope that it will be useful, but WITHOUT
 ** ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 ** FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 ** more details.
 **
 ** You should have received a copy of the GNU General Public License along
 ** with Supermodel.  If not, see <http://www.gnu.org/licenses/>.
 **/

/*
 * ScoreSync.cpp
 *
 * The games' score tables kept with a score server. See ScoreSync.h.
 */

#include "ScoreSync.h"

#include "Supermodel.h"
#include "Game.h"
#include "Model2/Model2.h"
#include "Model3/IEmulator.h"
#include "Model3/Model3.h"
#include "OSD/Logger.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

namespace ScoreSync
{
  using Clock = std::chrono::steady_clock;

  // The tables are looked at every 60 frames; a change is sent once they have kept still for that long (a game
  // writes a table, its copy and its checksum over several frames)
  static const unsigned CHECK_FRAMES = 60;
  static const auto RETRY = std::chrono::seconds(60);

  // The server is asked for new scores that often, and they wait that many frames after a change by the game
  static const auto POLL = std::chrono::seconds(4);
  static const unsigned HOLD_FRAMES = 45 * 60;

  struct Range { size_t offset, length; };
  struct Mirror { size_t offset, length; uint32_t address; std::string form; };

  // Poll: is there anything new; Play: the game's new scores; Sync: the server's, for the running game
  enum class Job { Poll, Play, Sync };

  struct Answer
  {
    int status = 0;     // HTTP status, 0: no answer
    std::string text;
  };

  static bool s_enabled = false;
  static std::string s_address;
  static unsigned s_port = 80;
  static std::string s_path;                // up to "event="
  static std::string s_cabinet;
  static unsigned s_timeout = 3000;
  static std::vector<Range> s_ranges;       // empty until the server has answered
  static std::vector<uint8_t> s_seen;       // the tables at the last look
  static std::vector<uint8_t> s_sent;       // the tables the server has
  static std::vector<Mirror> s_mirrors;
  static std::string s_version;             // the version of the scores the game has; empty: to be asked for
  static unsigned s_frames = 0;
  static unsigned s_hold = 0;               // frames to wait before the tables are written
  static bool s_silent = false;             // the server does not answer (said once)

  // The sender thread: one backup RAM at a time, the latest
  static std::thread s_thread;
  static std::mutex s_mutex;
  static std::condition_variable s_wake;
  static bool s_quit = false;
  static bool s_pending = false, s_busy = false, s_done = false;
  static std::vector<uint8_t> s_body;
  static Answer s_answer;
  static Clock::time_point s_retryAt;
  static std::vector<uint8_t> s_sending;    // the tables of the body being sent
  static std::vector<uint8_t> s_snapshot;   // that body (sync)
  static Job s_job = Job::Poll;
  static Clock::time_point s_pollAt;

#ifdef _WIN32
  static std::wstring Wide(const std::string &s)
  {
    return std::wstring(s.begin(), s.end());
  }

  // (event empty: a GET)
  static Answer Post(const std::string &event, const std::vector<uint8_t> &body, unsigned timeoutMs)
  {
    const std::string path = event.empty() ? s_path.substr(0, s_path.find('?')) : s_path + event + "&cabinet=" + s_cabinet;
    Answer answer;
    HINTERNET session = WinHttpOpen(L"Supermodel", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
      return answer;
    WinHttpSetTimeouts(session, int(timeoutMs), int(timeoutMs), int(timeoutMs), int(timeoutMs));
    HINTERNET connection = WinHttpConnect(session, Wide(s_address).c_str(), INTERNET_PORT(s_port), 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, event.empty() ? L"GET" : L"POST", Wide(path).c_str(),
      nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
    if (request && WinHttpSendRequest(request, event.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Content-Type: application/octet-stream\r\n",
        event.empty() ? 0 : DWORD(-1L), body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID) body.data(), DWORD(body.size()), DWORD(body.size()), 0)
      && WinHttpReceiveResponse(request, nullptr))
    {
      DWORD status = 0, size = sizeof(status);
      WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
      char buffer[4096];
      DWORD read = 0;
      bool whole = false;
      while (WinHttpReadData(request, buffer, sizeof(buffer), &read))
      {
        if (read == 0)
        {
          whole = true;
          break;
        }
        answer.text.append(buffer, read);
        if (answer.text.size() > 0x100000)
          break;
      }
      // An answer cut short is no answer: half a table must not be written
      answer.status = whole ? int(status) : 0;
    }
    if (request)
      WinHttpCloseHandle(request);
    if (connection)
      WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return answer;
  }
#else
  static Answer Post(const std::string &, const std::vector<uint8_t> &, unsigned)
  {
    return Answer();
  }
#endif

  static std::vector<uint8_t> BackupRAM(IEmulator *emulator)
  {
    size_t size = 0;
    const uint8_t *ram = emulator->GetBackupRAM(&size);
    return ram ? std::vector<uint8_t>(ram, ram + size) : std::vector<uint8_t>();
  }

  static std::vector<uint8_t> Tables(const std::vector<uint8_t> &ram)
  {
    std::vector<uint8_t> tables;
    for (const Range &r : s_ranges)
      tables.insert(tables.end(), ram.begin() + r.offset, ram.begin() + r.offset + r.length);
    return tables;
  }

  // The main CPU's memory, where the games' working copies are
  static IBus *MainBus(IEmulator *emulator)
  {
    if (CModel3 *model3 = dynamic_cast<CModel3 *>(emulator))
      return static_cast<IBus *>(model3);
    if (CModel2 *model2 = dynamic_cast<CModel2 *>(emulator))
      return static_cast<II960Bus *>(model2);
    return nullptr;
  }

  // Writes bytes in the backup RAM and in its copies, those that held the same as it
  static void WriteLive(IEmulator *emulator, uint8_t *ram, size_t offset, const std::vector<uint8_t> &bytes)
  {
    IBus *bus = MainBus(emulator);
    // (whole words, for the copies)
    const size_t first = offset & ~size_t(3), last = (offset + bytes.size() + 3) & ~size_t(3);
    auto each = [&](const Mirror &m, auto &&f)
    {
      for (size_t i = first; i < last; i++)
      {
        const uint32_t from = uint32_t(i - m.offset);
        if (m.form == "raw")
          f(m.address + from, i);
        else if (i % 4 >= 2)
          f(m.address + from / 4 * 2 + uint32_t(m.form == "swap" ? 3 - i % 4 : i % 4 - 2), i);
      }
    };
    std::vector<const Mirror *> same;
    for (const Mirror &m : s_mirrors)
    {
      if (bus == nullptr || first < m.offset || last > m.offset + m.length)
        continue;
      bool equal = true;
      each(m, [&](uint32_t address, size_t i) { equal = equal && bus->Read8(address) == ram[i]; });
      if (equal)
        same.push_back(&m);
    }
    std::copy(bytes.begin(), bytes.end(), ram + offset);
    for (const Mirror *m : same)
      each(*m, [&](uint32_t address, size_t i) { bus->Write8(address, ram[i]); });
  }

  // Reads an answer; ram: the backup RAM, where its bytes are written (or nullptr: only the tables to watch).
  // snapshot: the one the answer is for, when the game runs: what the game changed since is left alone (its
  // counters, and their checksum, which it makes again itself)
  static unsigned Follow(IEmulator *emulator, const std::string &text, size_t size, uint8_t *ram, const std::vector<uint8_t> *snapshot = nullptr)
  {
    std::vector<Range> ranges;
    std::vector<Mirror> mirrors;
    unsigned written = 0;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
    {
      std::istringstream in(line);
      std::string command, bytes;
      size_t offset = 0, length = 0;
      in >> command >> std::hex >> offset;
      if (command == "watch" && in >> length && length > 0 && offset < size && length <= size - offset)
        ranges.push_back({ offset, length });
      else if (command == "mirror" && offset % 4 == 0)
      {
        uint32_t address = 0;
        std::string form;
        if (in >> length >> address >> form && offset < size && length <= size - offset && (form == "raw" || form == "low" || form == "swap"))
          mirrors.push_back({ offset, length, address, form });
      }
      else if (command == "write" && in >> bytes && ram != nullptr && offset < size && bytes.size() / 2 <= size - offset)
      {
        if (bytes.size() % 2 != 0 || bytes.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
          continue;
        std::vector<uint8_t> data;
        for (size_t i = 0; i < bytes.size() / 2; i++)
          data.push_back(uint8_t(std::stoul(bytes.substr(i * 2, 2), nullptr, 16)));
        if (snapshot == nullptr)
          std::copy(data.begin(), data.end(), ram + offset);
        else if (std::equal(data.begin(), data.end(), ram + offset) || !std::equal(ram + offset, ram + offset + data.size(), snapshot->begin() + offset))
          continue;
        else
          WriteLive(emulator, ram, offset, data);
        written += unsigned(data.size());
      }
    }
    if (!ranges.empty())
    {
      s_ranges = ranges;
      s_mirrors = mirrors;
    }
    return written;
  }

  // The version an answer gives, or nothing
  static std::string Version(const std::string &text)
  {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
      if (line.rfind("version ", 0) == 0)
        return line.substr(8);
    return std::string();
  }

  static void Sender()
  {
    std::unique_lock<std::mutex> lock(s_mutex);
    for (;;)
    {
      s_wake.wait(lock, [] { return s_quit || s_pending; });
      if (s_quit)
        return;
      s_pending = false;
      std::vector<uint8_t> body;
      body.swap(s_body);
      const char *event = s_job == Job::Poll ? "" : s_job == Job::Play ? "play" : "sync";
      lock.unlock();
      Answer answer = Post(event, body, s_timeout);
      lock.lock();
      s_answer = answer;
      s_busy = false;
      s_done = true;
    }
  }

  static bool SetServer(const std::string &server, const std::string &game, const std::string &cabinet)
  {
    std::string s = server;
    if (s.rfind("http://", 0) == 0)
      s = s.substr(7);
    s = s.substr(0, s.find('/'));
    s_port = 80;
    size_t colon = s.rfind(':');
    if (colon != std::string::npos)
    {
      unsigned long port = strtoul(s.c_str() + colon + 1, nullptr, 10);
      if (port == 0 || port > 65535)
        return false;
      s_port = unsigned(port);
      s = s.substr(0, colon);
    }
    s_address = s;
    s_path = "/supermodel/scores/" + game + "?event=";
    s_cabinet.clear();
    for (char c : cabinet)
      if (isalnum((unsigned char) c) || c == '-' || c == '_' || c == '.')
        s_cabinet += c;
    return !s_address.empty();
  }

  void Start(IEmulator *emulator, const std::string &server, const std::string &cabinet, unsigned timeoutMs)
  {
    s_enabled = false;
    if (server.empty())
    {
      ErrorLog("Scores: ScoreSync is on but ScoreServer gives no server, the game runs with its own.");
      return;
    }
#ifndef _WIN32
    ErrorLog("Scores: the score server is not available on this system, the game runs with its own.");
    return;
#endif
    std::vector<uint8_t> ram = BackupRAM(emulator);
    if (ram.empty())
      return;
    if (!SetServer(server, emulator->GetGame().name, cabinet))
    {
      ErrorLog("Scores: '%s' is not a server's address (host:port).", server.c_str());
      return;
    }
    s_timeout = timeoutMs;
    Answer answer = Post("start", ram, timeoutMs);
    if (answer.status == 404)
    {
      InfoLog("Scores: the server keeps none for this game.");
      return;
    }
    s_enabled = true;
    s_ranges.clear();
    s_mirrors.clear();
    s_sent.clear();
    s_version.clear();
    s_frames = s_hold = 0;
    s_silent = answer.status != 200;
    s_pollAt = Clock::now() + POLL;
    if (answer.status == 200)
    {
      size_t size = 0;
      uint8_t *live = emulator->GetBackupRAM(&size);
      unsigned written = Follow(emulator, answer.text, size, live);
      s_version = Version(answer.text);
      s_sent = s_seen = Tables(BackupRAM(emulator));
      InfoLog("Scores: %u bytes of the server's scores put in the game.", written);
    }
    else
    {
      ErrorLog("Scores: no answer from %s:%u (%d), the game runs with its own.", s_address.c_str(), s_port, answer.status);
      s_retryAt = Clock::now() + RETRY;
    }
    s_quit = s_pending = s_busy = s_done = false;
    s_thread = std::thread(Sender);
  }

  // The sender's answer, when it has come
  static void TakeAnswer(IEmulator *emulator)
  {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_done)
      return;
    s_done = false;
    if (s_answer.status != 200)
    {
      s_retryAt = Clock::now() + RETRY;
      if (!s_silent)
        ErrorLog("Scores: no answer from the server (%d), tried again later.", s_answer.status);
      s_silent = true;
      return;
    }
    s_silent = false;
    const std::string version = Version(s_answer.text);
    if (s_job == Job::Poll)
    {
      if (version != s_version)
        s_version.clear();
      return;
    }
    size_t size = 0;
    uint8_t *live = emulator->GetBackupRAM(&size);
    const bool first = s_ranges.empty();
    if (s_job == Job::Play)
    {
      Follow(emulator, s_answer.text, size, nullptr);
      s_version.clear();      // (its own scores are new: the tables are set right after the hold)
      if (first)
        s_seen = Tables(BackupRAM(emulator));     // (their first look: not a change by the game)
      else
        s_sent = s_sending;
      InfoLog("Scores: sent to the server.");
      return;
    }
    // Written only if the game did not touch its tables meanwhile
    if (s_hold > 0 || Tables(BackupRAM(emulator)) != s_sending)
      return;
    if (version.empty())      // (the game was writing: asked again a little later)
    {
      s_retryAt = Clock::now() + POLL;
      return;
    }
    const unsigned written = Follow(emulator, s_answer.text, size, live, &s_snapshot);
    s_sent = s_seen = Tables(BackupRAM(emulator));
    s_version = version;
    if (written > 0)
      InfoLog("Scores: %u bytes of the server's scores put in the running game.", written);
  }

  static void Send(Job job, const std::vector<uint8_t> &ram, const std::vector<uint8_t> &tables)
  {
    s_job = job;
    s_sending = tables;
    s_body = ram;
    if (job == Job::Sync)
      s_snapshot = ram;
    s_busy = s_pending = true;
    s_wake.notify_one();
  }

  void Frame(IEmulator *emulator)
  {
    if (!s_enabled)
      return;
    TakeAnswer(emulator);
    if (s_hold > 0)
      s_hold--;
    if (++s_frames < CHECK_FRAMES)
      return;
    s_frames = 0;
    std::vector<uint8_t> ram = BackupRAM(emulator);
    std::vector<uint8_t> tables = Tables(ram);
    const bool still = tables == s_seen;
    s_seen = tables;
    if (!still)
      s_hold = HOLD_FRAMES;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_busy || s_done || Clock::now() < s_retryAt)
      return;
    // (no table known yet: the server did not answer at the start, it is asked again)
    if (s_ranges.empty() || (still && tables != s_sent))
      Send(Job::Play, ram, tables);
    else if (still && s_hold == 0 && s_version.empty())
      Send(Job::Sync, ram, tables);
    else if (!s_version.empty() && Clock::now() >= s_pollAt)
    {
      s_pollAt = Clock::now() + POLL;
      Send(Job::Poll, {}, {});
    }
  }

  void Stop(IEmulator *emulator)
  {
    if (!s_enabled)
      return;
    {
      std::lock_guard<std::mutex> lock(s_mutex);
      s_quit = true;
    }
    s_wake.notify_one();
    s_thread.join();
    TakeAnswer(emulator);
    std::vector<uint8_t> ram = BackupRAM(emulator);
    if (s_ranges.empty() || Tables(ram) != s_sent)
    {
      Answer answer = Post("stop", ram, (std::min)(s_timeout, 2000u));
      if (answer.status == 200)
        InfoLog("Scores: sent to the server.");
      else
        ErrorLog("Scores: not sent (%d), they stay in the NVRAM for the next start.", answer.status);
    }
    s_enabled = false;
  }
}
