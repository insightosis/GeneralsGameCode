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

// RelayClient.h ///////////////////////////////////////////////////////////////
// Remote Edition: "LAN over the internet" by room code.
//
// When the environment variable ZH_RELAY_URL is set (for example
// wss://zh-relay.example.workers.dev/room/K7P2X?name=Sam), every UDP socket of the
// game is carried over one WebSocket to a relay room instead of the real network.
// The relay gives each player a virtual LAN address (10.77.0.x) and forwards packets,
// including LAN broadcasts, between the players in the same room. The rest of the
// game (LAN lobby, Direct Connect, the match itself) runs unchanged.
////////////////////////////////////////////////////////////////////////////////

#pragma once

#include "Lib/BaseType.h"

class RelayClient
{
public:
	/// The relay, or nullptr when ZH_RELAY_URL is not set (normal network play).
	static RelayClient *instance();

	/// Wait until the relay has assigned our virtual address. TRUE when ready.
	Bool waitReady(UnsignedInt timeoutMs);

	/// Our virtual LAN address in host byte order (0 until assigned).
	UnsignedInt getVirtualIP() const { return m_virtualIP; }

	void bindPort(UnsignedShort port);
	void unbindPort(UnsignedShort port);

	/// Queue a datagram. Returns len on success, -1 when the relay is down.
	Int send(UnsignedShort srcPort, UnsignedInt dstIP, UnsignedShort dstPort, const unsigned char *data, UnsignedInt len);

	/// Pop one datagram received for this port. Returns its length, or 0 when none is waiting.
	Int recv(UnsignedShort port, unsigned char *buf, UnsignedInt len, UnsignedInt *fromIP, UnsignedShort *fromPort);

	// internal (worker thread)
	void run();

private:
	RelayClient();
	~RelayClient();

	struct Impl;
	Impl *m_impl;
	volatile UnsignedInt m_virtualIP;
};
