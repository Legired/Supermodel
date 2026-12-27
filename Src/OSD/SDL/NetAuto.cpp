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
 * NetAuto.cpp
 *
 * See NetAuto.h. The message, a UDP broadcast on NetAutoPort:
 *
 *    SMLINK1 <game> <tag> <number> <state> <value> <port>
 *
 *    tag      random, one per machine
 *    number   1.., 0 while the machine chooses
 *    state    0 choosing, 1 in the session (value: milliseconds left before
 *             it ends), 2 running (value: bit k-1 set for each machine k of
 *             its ring)
 *    port     the machine's net board port
 *
 * Numbers: the smallest that no machine of the session has, the machines
 * choosing at the same time taking the free numbers in the order of their
 * addresses (then tags). The session ends at the earliest end any machine
 * says, so all of them end it at the same time.
 */

#ifdef SUPERMODEL_WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#endif

#include "NetAuto.h"
#include "OSD/Logger.h"
#include "Util/Format.h"

#ifdef SUPERMODEL_WIN32

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

namespace
{
  constexpr int MAX_MACHINES = 8;
  constexpr DWORD LISTEN_MS = 1500;     // heard before choosing
  constexpr DWORD ALIVE_MS = 3500;      // a machine not heard for longer is gone
  constexpr int   JOIN_MS = 1500;       // a session that ends sooner is not joined: the others would not all hear it

  struct Peer
  {
    ULONG    ip;
    unsigned tag;
    int      number;
    int      state;
    unsigned value;
    unsigned port;
    DWORD    seen;
    bool     session;     // heard during a session that this machine can be in (else: it runs, in another ring)
  };

  std::vector<Peer> s_peers;
  SOCKET            s_socket = INVALID_SOCKET;
  unsigned          s_tag;
  ULONG             s_mine, s_mask;
  unsigned          s_udpPort;
  std::string       s_game;
  std::thread       s_beacon;
  std::atomic_bool  s_quit = false;

  std::string IPText(ULONG ip)
  {
    char t[20];
    snprintf(t, sizeof t, "%u.%u.%u.%u", unsigned(ip & 0xff), unsigned(ip >> 8 & 0xff), unsigned(ip >> 16 & 0xff), unsigned(ip >> 24));
    return t;
  }

  ULONG IPValue(const char *text)
  {
    unsigned b[4];
    char end;
    if (sscanf_s(text, "%u.%u.%u.%u%c", &b[0], &b[1], &b[2], &b[3], &end, 1) != 4 || b[0] > 255 || b[1] > 255 || b[2] > 255 || b[3] > 255)
      return 0;
    return b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24;
  }

  // The card the machines share: an Ethernet or Wi-Fi card with an IPv4
  // address, one with a gateway first, a private address next; VPNs and
  // virtual cards left out. card (192.168.1) picks the one whose address
  // starts so.
  bool FindCard(const std::string &card)
  {
    ULONG size = 0;
    if (GetAdaptersInfo(nullptr, &size) != ERROR_BUFFER_OVERFLOW)
      return false;
    std::vector<unsigned char> buffer(size);
    IP_ADAPTER_INFO *list = reinterpret_cast<IP_ADAPTER_INFO *>(buffer.data());
    if (GetAdaptersInfo(list, &size) != NO_ERROR)
      return false;
    int best = 0;
    for (IP_ADAPTER_INFO *a = list; a; a = a->Next)
    {
      static const char *virt[] = { "vpn", "teamviewer", "virtual", "hyper-v", "vmware", "virtualbox", "tap-", "tap ", "tailscale",
                                    "zerotier", "radmin", "hamachi", "wireguard", "loopback", "bluetooth", "wintun", "npcap" };
      std::string desc = a->Description;
      std::transform(desc.begin(), desc.end(), desc.begin(), [](unsigned char c) { return char(tolower(c)); });
      bool skip = a->Type != MIB_IF_TYPE_ETHERNET && a->Type != IF_TYPE_IEEE80211;
      for (const char *v : virt)
        skip = skip || desc.find(v) != std::string::npos;
      for (IP_ADDR_STRING *ip = &a->IpAddressList; ip && !skip; ip = ip->Next)
      {
        ULONG addr = IPValue(ip->IpAddress.String), mask = IPValue(ip->IpMask.String);
        if (!addr || (addr & 0xff) == 127 || (addr & 0xffff) == 0xfea9 || !mask)
          continue;
        int score = 1;
        if (a->GatewayList.IpAddress.String[0] && strcmp(a->GatewayList.IpAddress.String, "0.0.0.0"))
          score += 4;
        if ((addr & 0xff) == 10 || (addr & 0xffff) == 0xa8c0 || ((addr & 0xff) == 172 && (addr >> 8 & 0xf0) == 16))
          score += 2;
        if (!card.empty())
          score = !strncmp(ip->IpAddress.String, card.c_str(), card.size()) ? score + 100 : 0;
        if (score > best)
        {
          best = score;
          s_mine = addr;
          s_mask = mask;
        }
      }
    }
    return best > 0;
  }

  void Say(int number, int state, unsigned value, unsigned port)
  {
    char msg[160];
    int n = snprintf(msg, sizeof msg, "SMLINK1 %s %u %d %d %u %u", s_game.c_str(), s_tag, number, state, value, port);
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(u_short(s_udpPort));
    to.sin_addr.s_addr = s_mine | ~s_mask;
    sendto(s_socket, msg, n, 0, reinterpret_cast<const sockaddr *>(&to), sizeof to);
  }

  // What another machine said within ms: its index, -1 nothing
  int Hear(int ms)
  {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s_socket, &set);
    timeval tv = { ms / 1000, ms % 1000 * 1000 };
    if (select(0, &set, nullptr, nullptr, &tv) <= 0)
      return -1;
    char msg[200], game[64];
    sockaddr_in from = {};
    int len = sizeof from;
    int n = recvfrom(s_socket, msg, sizeof msg - 1, 0, reinterpret_cast<sockaddr *>(&from), &len);
    if (n <= 0)
      return -1;
    msg[n] = 0;
    Peer p = {};
    if (sscanf_s(msg, "SMLINK1 %63s %u %d %d %u %u", game, unsigned(sizeof game), &p.tag, &p.number, &p.state, &p.value, &p.port) != 6 ||
        _stricmp(game, s_game.c_str()) || p.tag == s_tag || (from.sin_addr.s_addr & s_mask) != (s_mine & s_mask))
      return -1;
    p.ip = from.sin_addr.s_addr;
    p.seen = GetTickCount();
    p.session = p.state == 1;
    for (size_t i = 0; i < s_peers.size(); i++)
      if (s_peers[i].tag == p.tag)
      {
        p.session = p.session || s_peers[i].session;
        s_peers[i] = p;
        return int(i);
      }
    if (s_peers.size() >= 32)
      return -1;
    s_peers.push_back(p);
    return int(s_peers.size() - 1);
  }

  bool Alive(const Peer &p)
  {
    return GetTickCount() - p.seen < ALIVE_MS;
  }

  // In this machine's session, or in the ring made at its end
  bool InSession(const Peer &p)
  {
    return Alive(p) && p.session && p.state >= 1 && p.number >= 1 && p.number <= MAX_MACHINES;
  }

  // The number's port is taken by another ring's machine on this computer
  bool PortTaken(int number, unsigned basePort)
  {
    for (const Peer &p : s_peers)
      if (Alive(p) && !p.session && p.state == 2 && p.ip == s_mine && p.port == basePort + number - 1)
        return true;
    return false;
  }

  bool Before(ULONG ipA, unsigned tagA, ULONG ipB, unsigned tagB)
  {
    return ntohl(ipA) != ntohl(ipB) ? ntohl(ipA) < ntohl(ipB) : tagA < tagB;
  }

  int Choose(unsigned basePort)
  {
    bool taken[MAX_MACHINES + 1] = {};
    int rank = 0;
    for (int k = 1; k <= MAX_MACHINES; k++)
      taken[k] = PortTaken(k, basePort);
    for (const Peer &p : s_peers)
      if (InSession(p))
        taken[p.number] = true;
      else if (Alive(p) && p.state == 0 && Before(p.ip, p.tag, s_mine, s_tag))
        rank++;
    for (int k = 1; k <= MAX_MACHINES; k++)
      if (!taken[k] && rank-- == 0)
        return k;
    return 0;
  }

  void Close()
  {
    if (s_socket != INVALID_SOCKET)
      closesocket(s_socket);
    s_socket = INVALID_SOCKET;
  }
}

NetAutoResult NetAutoFind(const std::string &game, unsigned basePort, unsigned udpPort, unsigned waitMs,
                          const std::string &card, bool lastFirst, const std::function<bool(const std::string &)> &status)
{
  NetAutoResult alone;
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa))
    return alone;
  s_game = game;
  s_udpPort = udpPort;
  s_peers.clear();
  if (!FindCard(card))
  {
    ErrorLog("Automatic link: no network card%s%s, the machine runs alone.", card.empty() ? "" : " starting with ", card.c_str());
    return alone;
  }
  s_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL on = TRUE;
  setsockopt(s_socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&on), sizeof on);
  setsockopt(s_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&on), sizeof on);  // several machines on one computer
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(u_short(udpPort));
  if (s_socket == INVALID_SOCKET || bind(s_socket, reinterpret_cast<const sockaddr *>(&a), sizeof a))
  {
    ErrorLog("Automatic link: UDP port %u not opened (%d), the machine runs alone.", udpPort, WSAGetLastError());
    Close();
    return alone;
  }
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  s_tag = unsigned(c.LowPart ^ GetCurrentProcessId() << 16 ^ GetTickCount() * 2654435761u);
  InfoLog("Automatic link on %s, UDP %u: the machines running %s, a session of %u ms.", IPText(s_mine).c_str(), udpPort, game.c_str(), waitMs);

  auto stopped = [&](const std::string &text) { return status && !status(text); };

  // Heard before choosing. A session about to end is left to end first: the
  // machines in it make their ring without this one.
  auto ending = [&]() {
    for (const Peer &p : s_peers)
      if (Alive(p) && p.state == 1 && int(p.seen + p.value - GetTickCount()) < JOIN_MS)
        return true;
    return false;
  };
  DWORD start = GetTickCount(), said = 0, shown = 0;
  while (GetTickCount() - start < LISTEN_MS || ending())
  {
    if (GetTickCount() - said >= 250)
    {
      Say(0, 0, 0, 0);
      said = GetTickCount();
    }
    Hear(50);
    if (GetTickCount() - shown >= 200)
    {
      shown = GetTickCount();
      if (stopped("Looking for the other machines..."))
      {
        Close();
        return alone;
      }
    }
  }
  // The machines that run already have their ring. This one opens a session of
  // its own, or joins the one that is open: those started later make another ring
  int running = 0;
  for (Peer &p : s_peers)
    if (p.state != 1)
    {
      p.session = false;
      running += Alive(p) && p.state == 2;
    }
  if (running)
    InfoLog("Automatic link: %d machine%s already run%s %s, another ring is made with those started now.", running, running > 1 ? "s" : "", running > 1 ? "" : "s", game.c_str());

  // The session's end: the earliest one said, else this machine's
  DWORD end = GetTickCount() + waitMs;
  for (const Peer &p : s_peers)
    if (Alive(p) && p.state == 1 && int(p.seen + p.value - end) < 0)
      end = p.seen + p.value;

  // A number, kept when no machine before this one in the order says the same
  int number = 0;
  for (int round = 0; round < 4 && !number; round++)
  {
    number = Choose(basePort);
    if (!number)
      break;
    bool clash = false;
    for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 600 && !clash;)
    {
      if (GetTickCount() - said >= 150)
      {
        Say(number, 1, unsigned(std::max<int>(0, int(end - GetTickCount()))), basePort + number - 1);
        said = GetTickCount();
      }
      int i = Hear(50);
      clash = i >= 0 && InSession(s_peers[i]) && s_peers[i].number == number && Before(s_peers[i].ip, s_peers[i].tag, s_mine, s_tag);
    }
    if (clash)
    {
      InfoLog("Automatic link: number %d taken at the same time by another machine, chosen again.", number);
      number = 0;
    }
  }
  if (!number)
  {
    ErrorLog("Automatic link: no free number among 1..%d, the machine runs alone.", MAX_MACHINES);
    Close();
    return alone;
  }

  // The session: the others join it until its end
  while (int(end - GetTickCount()) > 0)
  {
    if (GetTickCount() - said >= 250)
    {
      Say(number, 1, unsigned(end - GetTickCount()), basePort + number - 1);
      said = GetTickCount();
    }
    int i = Hear(50);
    if (i >= 0)
    {
      const Peer &p = s_peers[i];
      if (p.state == 1 && int(p.seen + p.value - end) < 0)
        end = p.seen + p.value;
      if (InSession(p) && p.number == number && Before(p.ip, p.tag, s_mine, s_tag))
      {
        int again = Choose(basePort);
        InfoLog("Automatic link: %s is number %d too, this machine takes %d.", IPText(p.ip).c_str(), number, again);
        if (!again)
        {
          Close();
          return alone;
        }
        number = again;
      }
    }
    if (GetTickCount() - shown >= 200)
    {
      shown = GetTickCount();
      int others = 0;
      for (const Peer &p : s_peers)
        others += InSession(p);
      char text[160];
      snprintf(text, sizeof text, "Machine %d - %d other%s found - start in %d s", number, others, others == 1 ? "" : "s",
               std::max(0, int(end - GetTickCount()) + 999) / 1000);
      if (stopped(text))
      {
        Close();
        return alone;
      }
    }
  }

  // The ring: this machine and the session's others, in the order of their numbers
  ULONG ipOf[MAX_MACHINES + 1] = {};
  unsigned portOf[MAX_MACHINES + 1] = {};
  ipOf[number] = s_mine;
  portOf[number] = basePort + number - 1;
  auto add = [&](const Peer &p) {
    if (InSession(p) && p.number != number)
    {
      ipOf[p.number] = p.ip;
      portOf[p.number] = p.port ? p.port : basePort + p.number - 1;
    }
  };
  for (const Peer &p : s_peers)
    add(p);
  // The machines that ended the session at the same time say who they found:
  // one this machine missed is added
  unsigned ring = 0;
  for (int k = 1; k <= MAX_MACHINES; k++)
    ring |= ipOf[k] ? 1u << (k - 1) : 0;
  for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 700;)
  {
    if (GetTickCount() - said >= 150)
    {
      Say(number, 2, ring, basePort + number - 1);
      said = GetTickCount();
    }
    int i = Hear(50);
    if (i >= 0 && s_peers[i].state == 2 && InSession(s_peers[i]))
    {
      add(s_peers[i]);
      for (int k = 1; k <= MAX_MACHINES; k++)
        if ((s_peers[i].value >> (k - 1) & 1) && !ipOf[k])
          for (const Peer &p : s_peers)
            if (p.number == k)
              add(p);
      for (int k = 1; k <= MAX_MACHINES; k++)
        ring |= ipOf[k] ? 1u << (k - 1) : 0;
    }
  }

  std::vector<int> numbers;
  for (int k = 1; k <= MAX_MACHINES; k++)
    if (ipOf[k])
      numbers.push_back(k);
  if (numbers.size() < 2)
  {
    InfoLog("Automatic link: no other machine found, this one runs alone.");
    Close();
    return alone;
  }
  size_t at = std::find(numbers.begin(), numbers.end(), number) - numbers.begin();
  int next = numbers[(at + (lastFirst ? numbers.size() - 1 : 1)) % numbers.size()];

  NetAutoResult r;
  r.linked = true;
  r.number = int(at) + 1;     // no gap: a number can be missing (a machine gone, a port taken), and the games need a 1
  r.count = int(numbers.size());
  r.portIn = basePort + number - 1;
  r.nextAddress = ipOf[next] == s_mine ? "127.0.0.1" : IPText(ipOf[next]);
  r.nextPort = portOf[next];
  std::string list;
  for (int k : numbers)
    list += Util::Format() << (list.empty() ? "" : ", ") << k << " " << IPText(ipOf[k]) << ":" << portOf[k];
  InfoLog("Automatic link: this machine is %d of %d (%s), the ring: %s; next %s:%u.", r.number, r.count, IPText(s_mine).c_str(), list.c_str(),
          r.nextAddress.c_str(), r.nextPort);

  // Running: said every second, so a machine started later leaves this ring alone
  s_quit = false;
  s_beacon = std::thread([number, ring, basePort]() {
    while (!s_quit)
    {
      Say(number, 2, ring, basePort + number - 1);
      for (int i = 0; i < 10 && !s_quit; i++)
        Sleep(100);
    }
  });
  return r;
}

void NetAutoStop()
{
  s_quit = true;
  if (s_beacon.joinable())
    s_beacon.join();
  Close();
}

#else

NetAutoResult NetAutoFind(const std::string &, unsigned, unsigned, unsigned, const std::string &, bool, const std::function<bool(const std::string &)> &)
{
  ErrorLog("Automatic link: not available on this system, the machine runs alone.");
  return NetAutoResult();
}

void NetAutoStop()
{
}

#endif  // SUPERMODEL_WIN32
