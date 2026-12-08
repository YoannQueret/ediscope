/*
    EDIScope - DAB+/EDI diagnostic player
    Copyright (C) 2025-2026 Yoann Queret

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "edi_network_source.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif


// --- EDITCPSource -----------------------------------------------------------------
EDITCPSource::EDITCPSource(std::string host, int port, EnsembleSourceObserver *observer) :
		EDISource("tcp://" + host + ":" + std::to_string(port), observer),
		host(host), port(port) {
}

// a host that ignores the connection request (packets dropped, e.g. by a firewall) is given up on
// after this long, instead of the system's own timeout (~21 s on Windows, ~2 min on Linux) - an
// EDI server that is reachable answers within milliseconds
static const int CONNECT_TIMEOUT_MS = 5000;
static const int CONNECT_POLL_MS = 100;	// how quickly a disconnect request interrupts the attempt

static std::string ConnectTimeoutString() {
	return "no answer within " + std::to_string(CONNECT_TIMEOUT_MS / 1000) + " s";
}

#ifdef _WIN32
// the system's message for a Winsock error code (in English if available), without its trailing
// line break
static std::string WinsockErrorString(int error_code) {
	char buffer[256] = "";
	DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
	DWORD len = FormatMessageA(flags, nullptr, (DWORD) error_code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
			buffer, sizeof(buffer), nullptr);
	if(!len)
		len = FormatMessageA(flags, nullptr, (DWORD) error_code, 0, buffer, sizeof(buffer), nullptr);
	while(len && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n' || buffer[len - 1] == ' '))
		buffer[--len] = '\0';
	return len ? std::string(buffer) : "error " + std::to_string(error_code);
}

// connect(), given up after CONNECT_TIMEOUT_MS or as soon as do_exit is set (the user hitting
// "disconnect" must not hang the UI, which waits for this thread): 0 once connected (the socket
// back in blocking mode), else the error - WSAETIMEDOUT on timeout, WSAEINTR when interrupted
static int ConnectInterruptible(SOCKET sock, const struct sockaddr *addr, int addr_len, const std::atomic<bool>& do_exit) {
	u_long non_blocking = 1;
	if(ioctlsocket(sock, FIONBIO, &non_blocking) == SOCKET_ERROR)
		return WSAGetLastError();
	if(connect(sock, addr, addr_len) == SOCKET_ERROR) {
		int error_code = WSAGetLastError();
		if(error_code != WSAEWOULDBLOCK)
			return error_code;

		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(CONNECT_TIMEOUT_MS);
		while(true) {
			if(do_exit)
				return WSAEINTR;
			if(std::chrono::steady_clock::now() >= deadline)
				return WSAETIMEDOUT;
			fd_set write_fds, except_fds;
			FD_ZERO(&write_fds);
			FD_ZERO(&except_fds);
			FD_SET(sock, &write_fds);
			FD_SET(sock, &except_fds);
			struct timeval timeout = {0, CONNECT_POLL_MS * 1000};
			int result = select(0, nullptr, &write_fds, &except_fds, &timeout);
			if(result == SOCKET_ERROR)
				return WSAGetLastError();
			if(result == 0)
				continue;
			if(FD_ISSET(sock, &except_fds)) {
				int so_error = 0;
				int so_error_len = sizeof(so_error);
				if(getsockopt(sock, SOL_SOCKET, SO_ERROR, (char*) &so_error, &so_error_len) == SOCKET_ERROR)
					return WSAGetLastError();
				return so_error ? so_error : WSAECONNREFUSED;
			}
			break;	// writable: connected
		}
	}
	u_long blocking = 0;
	if(ioctlsocket(sock, FIONBIO, &blocking) == SOCKET_ERROR)
		return WSAGetLastError();
	return 0;
}

// Windows: the connected socket is handed over to EnsembleSource::ReadLoop as is (see input_socket)
void EDITCPSource::Init() {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	observer->EnsembleConnectionState(SourceConnectionState::CONNECTING, std::string());

	struct addrinfo *res = nullptr;
	int gai_result = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
	if(gai_result) {
		std::string error = gai_strerrorA(gai_result);
		fprintf(stderr, "EDITCPSource: error resolving '%s': %s\n", host.c_str(), error.c_str());
		observer->EnsembleConnectionState(SourceConnectionState::HOST_UNRESOLVED, error);
		return;
	}

	SOCKET sock = INVALID_SOCKET;
	int error_code = 0;
	for(struct addrinfo *rp = res; rp; rp = rp->ai_next) {
		sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if(sock == INVALID_SOCKET) {
			error_code = WSAGetLastError();
			continue;
		}
		error_code = ConnectInterruptible(sock, rp->ai_addr, (int) rp->ai_addrlen, do_exit);
		if(error_code == 0)
			break;
		closesocket(sock);
		sock = INVALID_SOCKET;
		if(error_code == WSAEINTR)
			break;
	}
	freeaddrinfo(res);

	if(sock == INVALID_SOCKET) {
		if(error_code == WSAEINTR)
			return;	// disconnected meanwhile
		std::string error = error_code == WSAETIMEDOUT ? ConnectTimeoutString() : WinsockErrorString(error_code);
		fprintf(stderr, "EDITCPSource: error connecting to '%s:%d': %s\n", host.c_str(), port, error.c_str());
		observer->EnsembleConnectionState(SourceConnectionState::CONNECT_FAILED, error);
		return;
	}

	input_socket = sock;
	observer->EnsembleConnectionState(SourceConnectionState::CONNECTED, std::string());
}
#else
// connect(), given up after CONNECT_TIMEOUT_MS or as soon as do_exit is set (the user hitting
// "disconnect" must not hang the UI, which waits for this thread): 0 once connected (the socket
// back in its original mode), else the error - ETIMEDOUT on timeout, EINTR when interrupted
static int ConnectInterruptible(int sock, const struct sockaddr *addr, socklen_t addr_len, const std::atomic<bool>& do_exit) {
	int flags = fcntl(sock, F_GETFL);
	if(flags == -1 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) == -1)
		return errno;
	if(connect(sock, addr, addr_len) == -1) {
		if(errno != EINPROGRESS)
			return errno;

		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(CONNECT_TIMEOUT_MS);
		while(true) {
			if(do_exit)
				return EINTR;
			if(std::chrono::steady_clock::now() >= deadline)
				return ETIMEDOUT;
			struct pollfd pfd = {sock, POLLOUT, 0};
			int result = poll(&pfd, 1, CONNECT_POLL_MS);
			if(result == -1) {
				if(errno == EINTR)
					continue;
				return errno;
			}
			if(result == 0)
				continue;
			int so_error = 0;
			socklen_t so_error_len = sizeof(so_error);
			if(getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &so_error_len) == -1)
				return errno;
			if(so_error)
				return so_error;
			break;	// connected
		}
	}
	if(fcntl(sock, F_SETFL, flags) == -1)
		return errno;
	return 0;
}

void EDITCPSource::Init() {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	observer->EnsembleConnectionState(SourceConnectionState::CONNECTING, std::string());

	struct addrinfo *res = nullptr;
	int gai_result = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
	if(gai_result) {
		std::string error = gai_result == EAI_SYSTEM ? strerror(errno) : gai_strerror(gai_result);
		fprintf(stderr, "EDITCPSource: error resolving '%s': %s\n", host.c_str(), error.c_str());
		observer->EnsembleConnectionState(SourceConnectionState::HOST_UNRESOLVED, error);
		return;
	}

	int sock = -1;
	int error_code = 0;
	for(struct addrinfo *rp = res; rp; rp = rp->ai_next) {
		sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if(sock == -1) {
			error_code = errno;
			continue;
		}
		error_code = ConnectInterruptible(sock, rp->ai_addr, rp->ai_addrlen, do_exit);
		if(error_code == 0)
			break;
		close(sock);
		sock = -1;
		if(error_code == EINTR)
			break;
	}
	freeaddrinfo(res);

	if(sock == -1) {
		if(error_code == EINTR)
			return;	// disconnected meanwhile
		std::string error = error_code == ETIMEDOUT ? ConnectTimeoutString() : strerror(error_code);
		fprintf(stderr, "EDITCPSource: error connecting to '%s:%d': %s\n", host.c_str(), port, error.c_str());
		observer->EnsembleConnectionState(SourceConnectionState::CONNECT_FAILED, error);
		return;
	}

	input_file = fdopen(sock, "rb");
	if(!input_file) {
		perror("EDITCPSource: error wrapping socket");
		close(sock);
		observer->EnsembleConnectionState(SourceConnectionState::CONNECT_FAILED, strerror(errno));
		return;
	}
	observer->EnsembleConnectionState(SourceConnectionState::CONNECTED, std::string());
}
#endif

void EDITCPSource::PrintSource() {
	fprintf(stderr, "EDITCPSource: reading EDI from tcp://%s:%d\n", host.c_str(), port);
}


// --- EDIUDPSource -----------------------------------------------------------------
EDIUDPSource::EDIUDPSource(std::string bind_addr, int port, EnsembleSourceObserver *observer) :
		EnsembleSource("udp://" + (bind_addr.empty() ? std::string("0.0.0.0") : bind_addr) + ":" + std::to_string(port), observer, "EDI", 65536),
		bind_addr(bind_addr), port(port) {
}

#ifdef _WIN32
// Windows: the same as below, with Winsock's types, error reporting and socket closing
int EDIUDPSource::Main() {
	SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
	if(sock == INVALID_SOCKET) {
		fprintf(stderr, "EDIUDPSource: error creating socket (%d)\n", WSAGetLastError());
		return 1;
	}

	BOOL reuse = TRUE;
	setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const char*) &reuse, sizeof(reuse));

	bool is_multicast = false;
	struct in_addr mcast_test_addr;
	if(!bind_addr.empty() && inet_pton(AF_INET, bind_addr.c_str(), &mcast_test_addr) == 1)
		is_multicast = IN_MULTICAST(ntohl(mcast_test_addr.s_addr));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if(bind(sock, (struct sockaddr*) &addr, sizeof(addr)) == SOCKET_ERROR) {
		fprintf(stderr, "EDIUDPSource: error binding to UDP port %d (%d)\n", port, WSAGetLastError());
		closesocket(sock);
		return 1;
	}

	if(is_multicast) {
		struct ip_mreq mreq;
		memset(&mreq, 0, sizeof(mreq));
		inet_pton(AF_INET, bind_addr.c_str(), &mreq.imr_multiaddr);
		mreq.imr_interface.s_addr = htonl(INADDR_ANY);
		if(setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*) &mreq, sizeof(mreq)) == SOCKET_ERROR) {
			fprintf(stderr, "EDIUDPSource: error joining multicast group %s (%d)\n", bind_addr.c_str(), WSAGetLastError());
			closesocket(sock);
			return 1;
		}
	}

	fprintf(stderr, "EDIUDPSource: receiving EDI from udp://%s:%d%s\n",
			bind_addr.empty() ? "0.0.0.0" : bind_addr.c_str(), port, is_multicast ? " (multicast)" : "");

	std::vector<uint8_t> buf(65536);

	fd_set fds;
	timeval select_timeval;

	while(!do_exit) {
		observer->EnsembleDoRegularWork();

		FD_ZERO(&fds);
		FD_SET(sock, &fds);
		select_timeval.tv_sec = 0;
		select_timeval.tv_usec = 100 * 1000;

		int ready_fds = select(0, &fds, nullptr, nullptr, &select_timeval);
		if(ready_fds == SOCKET_ERROR) {
			fprintf(stderr, "EDIUDPSource: error while select (%d)\n", WSAGetLastError());
			continue;
		}
		if(!ready_fds)
			continue;

		int bytes = recv(sock, (char*) &buf[0], (int) buf.size(), 0);
		if(bytes <= 0) {
			if(bytes == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)
				fprintf(stderr, "EDIUDPSource: error while recv (%d)\n", WSAGetLastError());
			continue;
		}

		ProcessDatagram(&buf[0], bytes);
	}

	closesocket(sock);
	return 0;
}
#else
int EDIUDPSource::Main() {
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if(sock == -1) {
		perror("EDIUDPSource: error creating socket");
		return 1;
	}

	int reuse = 1;
	setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	bool is_multicast = false;
	struct in_addr mcast_test_addr;
	if(!bind_addr.empty() && inet_pton(AF_INET, bind_addr.c_str(), &mcast_test_addr) == 1)
		is_multicast = IN_MULTICAST(ntohl(mcast_test_addr.s_addr));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if(bind(sock, (struct sockaddr*) &addr, sizeof(addr)) == -1) {
		fprintf(stderr, "EDIUDPSource: error binding to UDP port %d: %s\n", port, strerror(errno));
		close(sock);
		return 1;
	}

	if(is_multicast) {
		struct ip_mreq mreq;
		memset(&mreq, 0, sizeof(mreq));
		inet_pton(AF_INET, bind_addr.c_str(), &mreq.imr_multiaddr);
		mreq.imr_interface.s_addr = htonl(INADDR_ANY);
		if(setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == -1) {
			fprintf(stderr, "EDIUDPSource: error joining multicast group %s: %s\n", bind_addr.c_str(), strerror(errno));
			close(sock);
			return 1;
		}
	}

	fprintf(stderr, "EDIUDPSource: receiving EDI from udp://%s:%d%s\n",
			bind_addr.empty() ? "0.0.0.0" : bind_addr.c_str(), port, is_multicast ? " (multicast)" : "");

	int old_flags = fcntl(sock, F_GETFL);
	fcntl(sock, F_SETFL, (old_flags == -1 ? 0 : old_flags) | O_NONBLOCK);

	std::vector<uint8_t> buf(65536);

	fd_set fds;
	timeval select_timeval;

	while(!do_exit) {
		observer->EnsembleDoRegularWork();

		FD_ZERO(&fds);
		FD_SET(sock, &fds);
		select_timeval.tv_sec = 0;
		select_timeval.tv_usec = 100 * 1000;

		int ready_fds = select(sock + 1, &fds, nullptr, nullptr, &select_timeval);
		if(ready_fds == -1) {
			if(errno != EINTR)
				perror("EDIUDPSource: error while select");
			continue;
		}
		if(!(ready_fds && FD_ISSET(sock, &fds)))
			continue;

		ssize_t bytes = recv(sock, &buf[0], buf.size(), 0);
		if(bytes <= 0) {
			if(bytes == -1 && errno != EAGAIN && errno != EWOULDBLOCK)
				perror("EDIUDPSource: error while recv");
			continue;
		}

		ProcessDatagram(&buf[0], bytes);
	}

	close(sock);
	return 0;
}
#endif

void EDIUDPSource::ProcessDatagram(const uint8_t *buf, size_t bytes) {
	// a datagram is either one complete "AF"-prefixed AF packet, or a "PF"-prefixed
	// PFT fragment (ETSI TS 102 821 Annex B) that needs reassembling across datagrams
	if(bytes >= 2 && buf[0] == 'P' && buf[1] == 'F') {
		PFTFragment frag;
		if(!PFTFragment::Parse(buf, bytes, frag)) {
			fprintf(stderr, "EDIUDPSource: ignored malformed PFT fragment\n");
			return;
		}

		std::vector<uint8_t> af_packet;
		if(pft.PushFragment(frag, af_packet)) {
			// checked as a directly received AF packet would be: a forged or broken PFT packet could
			// rebuild anything, down to nothing at all
			if(!IsCompleteAFPacket(af_packet.data(), af_packet.size())) {
				fprintf(stderr, "EDIUDPSource: ignored PFT packet that doesn't rebuild a complete AF packet (%zu bytes)\n", af_packet.size());
				return;
			}
			ensemble_frames_count++;
			observer->EnsembleProcessFrame(&af_packet[0]);
		}
		return;
	}

	if(bytes < 12 || !(buf[0] == 'A' && buf[1] == 'F')) {
		fprintf(stderr, "EDIUDPSource: ignored %zu byte datagram without AF/PF sync\n", bytes);
		return;
	}

	if(!IsCompleteAFPacket(buf, bytes)) {
		fprintf(stderr, "EDIUDPSource: ignored AF packet with unexpected size (LEN %u, %zu bytes)\n", AFPacketLen(buf), bytes);
		return;
	}

	ensemble_frames_count++;
	observer->EnsembleProcessFrame(buf);
}
