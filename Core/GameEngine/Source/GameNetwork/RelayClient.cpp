/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 TheSuperHackers
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// RelayClient.cpp /////////////////////////////////////////////////////////////
// Carries the game's UDP traffic over a WebSocket relay room (see RelayClient.h).
//
// Wire format (binary WebSocket messages, integers big-endian):
//   server -> client  HELLO  : [1][virtualIP:4]
//   client -> server  DATA   : [2][dstIP:4][dstPort:2][srcPort:2][payload]
//   server -> client  DATA   : [3][srcIP:4][srcPort:2][dstPort:2][payload]
//   client -> server  PING   : [4]
// A dstIP of 255.255.255.255 (or any x.x.x.255) is delivered to every other player.
////////////////////////////////////////////////////////////////////////////////

#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameNetwork/RelayClient.h"

#if defined(_MSC_VER) && _MSC_VER >= 1900

#include <windows.h>
#include <winhttp.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <map>
#include <vector>
#include <string>

#pragma comment(lib, "winhttp.lib")

namespace
{
	const size_t MAX_QUEUE = 4096;      // packets kept per port before dropping the oldest
	const DWORD PING_INTERVAL_MS = 15000;

	struct RelayPacket
	{
		UnsignedInt fromIP;
		UnsignedShort fromPort;
		std::vector<unsigned char> data;
	};

	void putU32(unsigned char *p, UnsignedInt v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }
	void putU16(unsigned char *p, UnsignedShort v) { p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }
	UnsignedInt getU32(const unsigned char *p) { return ((UnsignedInt)p[0] << 24) | ((UnsignedInt)p[1] << 16) | ((UnsignedInt)p[2] << 8) | (UnsignedInt)p[3]; }
	UnsignedShort getU16(const unsigned char *p) { return (UnsignedShort)(((UnsignedShort)p[0] << 8) | (UnsignedShort)p[1]); }

	DWORD WINAPI relayThreadMain(LPVOID param)
	{
		((RelayClient *)param)->run();
		return 0;
	}
}

struct RelayClient::Impl
{
	std::wstring host;
	std::wstring path;
	INTERNET_PORT port;
	bool secure;

	CRITICAL_SECTION lock;      // protects inbox and bound
	CRITICAL_SECTION sendLock;  // serialises WinHttpWebSocketSend
	std::map<UnsignedShort, std::deque<RelayPacket> > inbox;
	std::map<UnsignedShort, int> bound;

	HINTERNET session;
	HINTERNET connection;
	HINTERNET request;
	HINTERNET socket;           // non-null while connected
	HANDLE readyEvent;
	DWORD lastSend;

	Impl() : port(0), secure(true), session(NULL), connection(NULL), request(NULL), socket(NULL), readyEvent(NULL), lastSend(0)
	{
		InitializeCriticalSection(&lock);
		InitializeCriticalSection(&sendLock);
		readyEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
	}

	void closeAll()
	{
		EnterCriticalSection(&sendLock);
		if (socket) { WinHttpWebSocketClose(socket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0); WinHttpCloseHandle(socket); socket = NULL; }
		LeaveCriticalSection(&sendLock);
		if (request) { WinHttpCloseHandle(request); request = NULL; }
		if (connection) { WinHttpCloseHandle(connection); connection = NULL; }
	}

	bool sendRaw(const unsigned char *buf, DWORD len)
	{
		bool ok = false;
		EnterCriticalSection(&sendLock);
		if (socket)
		{
			ok = WinHttpWebSocketSend(socket, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (PVOID)buf, len) == NO_ERROR;
			lastSend = GetTickCount();
		}
		LeaveCriticalSection(&sendLock);
		return ok;
	}

	bool connect()
	{
		if (!session)
			session = WinHttpOpen(L"ZeroHourRemote/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		if (!session)
			return false;
		connection = WinHttpConnect(session, host.c_str(), port, 0);
		if (!connection)
			return false;
		request = WinHttpOpenRequest(connection, L"GET", path.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
		if (!request)
			return false;
		if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0))
			return false;
		if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0))
			return false;
		if (!WinHttpReceiveResponse(request, NULL))
			return false;
		HINTERNET ws = WinHttpWebSocketCompleteUpgrade(request, 0);
		if (!ws)
			return false;
		WinHttpCloseHandle(request);
		request = NULL;
		EnterCriticalSection(&sendLock);
		socket = ws;
		LeaveCriticalSection(&sendLock);
		return true;
	}
};

RelayClient *RelayClient::instance()
{
	static bool s_checked = false;
	static RelayClient *s_instance = nullptr;
	if (!s_checked)
	{
		s_checked = true;
		const char *url = getenv("ZH_RELAY_URL");
		if (url && *url)
		{
			// parse  ws[s]://host[:port]/path?query   (also http[s]://)
			wchar_t wurl[2048];
			int n = MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 2048);
			if (n > 0)
			{
				std::wstring u(wurl);
				bool secure = true;
				size_t start = 0;
				if (u.compare(0, 6, L"wss://") == 0) start = 6;
				else if (u.compare(0, 8, L"https://") == 0) start = 8;
				else if (u.compare(0, 5, L"ws://") == 0) { start = 5; secure = false; }
				else if (u.compare(0, 7, L"http://") == 0) { start = 7; secure = false; }
				size_t slash = u.find(L'/', start);
				std::wstring hostPort = u.substr(start, slash == std::wstring::npos ? std::wstring::npos : slash - start);
				std::wstring path = slash == std::wstring::npos ? std::wstring(L"/") : u.substr(slash);
				INTERNET_PORT port = secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
				size_t colon = hostPort.find(L':');
				if (colon != std::wstring::npos)
				{
					port = (INTERNET_PORT)_wtoi(hostPort.c_str() + colon + 1);
					hostPort = hostPort.substr(0, colon);
				}
				if (!hostPort.empty() && port != 0)
				{
					s_instance = new RelayClient();
					s_instance->m_impl->host = hostPort;
					s_instance->m_impl->path = path;
					s_instance->m_impl->port = port;
					s_instance->m_impl->secure = secure;
					CreateThread(NULL, 0, relayThreadMain, s_instance, 0, NULL);
				}
			}
		}
	}
	return s_instance;
}

RelayClient::RelayClient() : m_impl(new Impl()), m_virtualIP(0)
{
}

RelayClient::~RelayClient()
{
	// lives for the whole process
}

Bool RelayClient::waitReady(UnsignedInt timeoutMs)
{
	if (m_virtualIP)
		return TRUE;
	WaitForSingleObject(m_impl->readyEvent, timeoutMs);
	return m_virtualIP != 0;
}

void RelayClient::bindPort(UnsignedShort port)
{
	EnterCriticalSection(&m_impl->lock);
	m_impl->bound[port]++;
	LeaveCriticalSection(&m_impl->lock);
}

void RelayClient::unbindPort(UnsignedShort port)
{
	EnterCriticalSection(&m_impl->lock);
	std::map<UnsignedShort, int>::iterator it = m_impl->bound.find(port);
	if (it != m_impl->bound.end() && --it->second <= 0)
	{
		m_impl->bound.erase(it);
		m_impl->inbox.erase(port);
	}
	LeaveCriticalSection(&m_impl->lock);
}

Int RelayClient::send(UnsignedShort srcPort, UnsignedInt dstIP, UnsignedShort dstPort, const unsigned char *data, UnsignedInt len)
{
	if (len > 65000)
		return -1;
	std::vector<unsigned char> buf(9 + len);
	buf[0] = 2;
	putU32(&buf[1], dstIP);
	putU16(&buf[5], dstPort);
	putU16(&buf[7], srcPort);
	if (len)
		memcpy(&buf[9], data, len);
	return m_impl->sendRaw(&buf[0], (DWORD)buf.size()) ? (Int)len : -1;
}

Int RelayClient::recv(UnsignedShort port, unsigned char *buf, UnsignedInt len, UnsignedInt *fromIP, UnsignedShort *fromPort)
{
	Int result = 0;
	EnterCriticalSection(&m_impl->lock);
	std::map<UnsignedShort, std::deque<RelayPacket> >::iterator it = m_impl->inbox.find(port);
	if (it != m_impl->inbox.end() && !it->second.empty())
	{
		RelayPacket &p = it->second.front();
		UnsignedInt n = (UnsignedInt)p.data.size();
		if (n > len)
			n = len;
		if (n)
			memcpy(buf, &p.data[0], n);
		if (fromIP) *fromIP = p.fromIP;
		if (fromPort) *fromPort = p.fromPort;
		result = (Int)n;
		it->second.pop_front();
	}
	LeaveCriticalSection(&m_impl->lock);
	return result;
}

void RelayClient::run()
{
	Impl *im = m_impl;
	std::vector<unsigned char> msg;
	std::vector<unsigned char> chunk(65536);
	DWORD backoff = 1000;

	for (;;)
	{
		if (!im->connect())
		{
			im->closeAll();
			Sleep(backoff);
			if (backoff < 8000) backoff *= 2;
			continue;
		}
		backoff = 1000;
		msg.clear();

		for (;;)
		{
			// keep the connection alive while the game is quiet
			if (GetTickCount() - im->lastSend > PING_INTERVAL_MS)
			{
				unsigned char ping = 4;
				im->sendRaw(&ping, 1);
			}

			DWORD got = 0;
			WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
			DWORD err = WinHttpWebSocketReceive(im->socket, &chunk[0], (DWORD)chunk.size(), &got, &type);
			if (err != NO_ERROR || type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
				break;
			msg.insert(msg.end(), chunk.begin(), chunk.begin() + got);
			if (type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
				continue;   // wait for the rest of the message
			if (type != WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE)
			{
				msg.clear();
				continue;
			}

			if (msg.size() >= 5 && msg[0] == 1)
			{
				m_virtualIP = getU32(&msg[1]);
				SetEvent(im->readyEvent);
			}
			else if (msg.size() >= 9 && msg[0] == 3)
			{
				RelayPacket p;
				p.fromIP = getU32(&msg[1]);
				p.fromPort = getU16(&msg[5]);
				UnsignedShort dstPort = getU16(&msg[7]);
				p.data.assign(msg.begin() + 9, msg.end());
				EnterCriticalSection(&im->lock);
				if (im->bound.find(dstPort) != im->bound.end())
				{
					std::deque<RelayPacket> &q = im->inbox[dstPort];
					if (q.size() >= MAX_QUEUE)
						q.pop_front();
					q.push_back(p);
				}
				LeaveCriticalSection(&im->lock);
			}
			msg.clear();
		}

		im->closeAll();
		Sleep(500);
	}
}

#else // old compilers (VC6): the relay is not available, normal network play only

RelayClient *RelayClient::instance() { return nullptr; }
RelayClient::RelayClient() : m_impl(nullptr), m_virtualIP(0) {}
RelayClient::~RelayClient() {}
Bool RelayClient::waitReady(UnsignedInt) { return FALSE; }
void RelayClient::bindPort(UnsignedShort) {}
void RelayClient::unbindPort(UnsignedShort) {}
Int RelayClient::send(UnsignedShort, UnsignedInt, UnsignedShort, const unsigned char *, UnsignedInt) { return -1; }
Int RelayClient::recv(UnsignedShort, unsigned char *, UnsignedInt, UnsignedInt *, UnsignedShort *) { return 0; }
void RelayClient::run() {}

#endif
