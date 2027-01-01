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

#include "radiodns.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windns.h>
#include <wincrypt.h>
// wincrypt.h defines names of its own that collide with OpenSSL's types (X509_NAME, ...): dropped
// here, before the OpenSSL headers below - only CertOpenSystemStore()/CertEnumCertificatesInStore()
// are used from it (see LoadTrustStore())
#undef X509_NAME
#undef X509_EXTENSIONS
#undef X509_CERT_PAIR
#undef PKCS7_ISSUER_AND_SERIAL
#undef PKCS7_SIGNER_INFO
#undef OCSP_REQUEST
#undef OCSP_RESPONSE
#include <strings.h>
#else
#include <arpa/nameser.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <resolv.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "xml_tree.h"

#ifdef _WIN32
// Windows: a socket is closed with closesocket() - every close() below is on a socket
#define close(fd) closesocket(fd)
#endif


#ifndef _WIN32
static const int DNS_PACKET_BUF_SIZE = NS_PACKETSZ * 4;
#endif
static const int HTTP_TIMEOUT_S = 5;
static const int HTTP_MAX_REDIRECTS = 5;
// how long a fetched SI.xml or logo is shared (see SharedFetch)
static const int HTTP_SHARE_S = 60;
// a failure that may be passing (no response, an incomplete one, a server error): tried again, up to
// twice, after that long (then twice as long)
static const int HTTP_RETRY_DELAY_MS = 1000;
static const int HTTP_ATTEMPTS = 3;
// fetches running at the same time towards one server, at most (as web browsers do): a server hit
// by dozens of TLS handshakes at once may leave some of them unanswered (seen with a logo server)
static const int HTTP_PER_HOST = 4;
// how HttpsGet() reports a certificate the system's root certificates don't vouch for - the one
// failure worth telling apart from a network/protocol one, and never worth retrying
static const char TLS_CERT_ERROR_PREFIX[] = "invalid TLS certificate:";


std::string RadioDNSResolver::DeriveGCC(int ecc, uint32_t sid, bool sid_32bit) {
	// ETSI TS 103 270 Annex A.1
	int country_nibble;
	int ecc_value;

	if(sid_32bit) {
		// data service: Country Code = 3rd nibble, ECC = 1st+2nd nibbles - both from the SId itself
		country_nibble = (sid >> 20) & 0xF;
		ecc_value = (sid >> 24) & 0xFF;
	} else {
		// audio service: Country Code = 1st nibble of the (16-bit) SId; ECC comes from FIG 0/9
		country_nibble = (sid >> 12) & 0xF;
		ecc_value = ecc;
	}

	if(ecc_value < 0 || ecc_value > 0xFF)
		return "";

	char buf[4];
	snprintf(buf, sizeof(buf), "%x%02x", country_nibble, ecc_value);
	return buf;
}

namespace {

void DABHexComponents(int eid, uint32_t sid, bool sid_32bit, int scids, std::string& eid_hex, std::string& sid_hex, std::string& scids_hex) {
	char buf[16];

	snprintf(buf, sizeof(buf), sid_32bit ? "%08x" : "%04x", sid);
	sid_hex = buf;

	snprintf(buf, sizeof(buf), "%04x", eid);
	eid_hex = buf;

	snprintf(buf, sizeof(buf), "%x", scids);
	scids_hex = buf;
}

}	// anonymous namespace

std::string RadioDNSResolver::BuildDABFQDN(const std::string& gcc, int eid, uint32_t sid, bool sid_32bit, int scids, const std::string& uatype) {
	std::string eid_hex, sid_hex, scids_hex;
	DABHexComponents(eid, sid, sid_32bit, scids, eid_hex, sid_hex, scids_hex);

	std::string fqdn;
	if(!uatype.empty())
		fqdn += uatype + ".";
	fqdn += scids_hex + "." + sid_hex + "." + eid_hex + "." + gcc + ".dab.radiodns.org";
	return fqdn;
}

std::string RadioDNSResolver::BuildDABBearerURI(const std::string& gcc, int eid, uint32_t sid, bool sid_32bit, int scids, const std::string& uatype) {
	std::string eid_hex, sid_hex, scids_hex;
	DABHexComponents(eid, sid, sid_32bit, scids, eid_hex, sid_hex, scids_hex);

	std::string uri = "dab:" + gcc + "." + eid_hex + "." + sid_hex + "." + scids_hex;
	if(!uatype.empty())
		uri += "." + uatype;
	return uri;
}

#ifdef _WIN32
// Windows: no res_query()/ns_*() - DnsQuery() (dnsapi), with the same results and messages
bool RadioDNSResolver::QueryCNAME(const std::string& fqdn, std::string& target, std::string& error) {
	PDNS_RECORDA records = nullptr;
	DNS_STATUS status = DnsQuery_A(fqdn.c_str(), DNS_TYPE_CNAME, DNS_QUERY_STANDARD, nullptr, (PDNS_RECORD*) &records, nullptr);
	if(status != 0) {
		error = (status == DNS_ERROR_RCODE_NAME_ERROR) ? "not registered with RadioDNS (NXDOMAIN)" :
				(status == DNS_INFO_NO_RECORDS) ? "no CNAME record (not registered with RadioDNS)" :
				"DNS query failed (error " + std::to_string(status) + ")";
		return false;
	}

	bool found = false;
	for(PDNS_RECORDA rr = records; rr && !found; rr = rr->pNext) {
		if(rr->wType != DNS_TYPE_CNAME || !rr->Data.CNAME.pNameHost)
			continue;
		target = rr->Data.CNAME.pNameHost;
		found = true;
	}
	DnsRecordListFree((PDNS_RECORD) records, DnsFreeRecordList);

	if(!found)
		error = "no CNAME record in DNS response";
	return found;
}

bool RadioDNSResolver::QuerySRV(const std::string& fqdn, std::string& target, int& port, std::string& error) {
	PDNS_RECORDA records = nullptr;
	DNS_STATUS status = DnsQuery_A(fqdn.c_str(), DNS_TYPE_SRV, DNS_QUERY_STANDARD, nullptr, (PDNS_RECORD*) &records, nullptr);
	if(status != 0) {
		error = (status == DNS_ERROR_RCODE_NAME_ERROR || status == DNS_INFO_NO_RECORDS) ?
				"Authoritative FQDN found, but no SRV record for this application" :
				"DNS query failed (error " + std::to_string(status) + ")";
		return false;
	}

	// lowest SRV priority value wins (RFC 2782); weight is ignored (we only ever use one target)
	int best_priority = -1;
	for(PDNS_RECORDA rr = records; rr; rr = rr->pNext) {
		if(rr->wType != DNS_TYPE_SRV || !rr->Data.SRV.pNameTarget)
			continue;
		int priority = rr->Data.SRV.wPriority;
		if(best_priority == -1 || priority < best_priority) {
			best_priority = priority;
			target = rr->Data.SRV.pNameTarget;
			port = rr->Data.SRV.wPort;
		}
	}
	DnsRecordListFree((PDNS_RECORD) records, DnsFreeRecordList);

	if(best_priority == -1) {
		error = "no usable SRV record in DNS response";
		return false;
	}
	return true;
}

int RadioDNSResolver::ConnectTCP(const std::string& host, int port, std::string& error) {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	char port_str[8];
	snprintf(port_str, sizeof(port_str), "%d", port);

	struct addrinfo *addr_res = nullptr;
	int gai_err = getaddrinfo(host.c_str(), port_str, &hints, &addr_res);
	if(gai_err != 0) {
		// gai_strerrorA(): gai_strerror() returns wide characters with UNICODE (set by Qt)
		error = std::string("can't resolve host '") + host + "': " + gai_strerrorA(gai_err);
		return -1;
	}

	// non-blocking connect with a timeout, as below
	SOCKET fd = INVALID_SOCKET;
	for(struct addrinfo *rp = addr_res; rp; rp = rp->ai_next) {
		fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if(fd == INVALID_SOCKET)
			continue;

		u_long non_blocking = 1;
		ioctlsocket(fd, FIONBIO, &non_blocking);

		if(connect(fd, rp->ai_addr, (int) rp->ai_addrlen) == 0)
			break;	// connected immediately (rare for TCP, but possible)

		if(WSAGetLastError() == WSAEWOULDBLOCK) {
			fd_set write_fds, error_fds;
			FD_ZERO(&write_fds);
			FD_ZERO(&error_fds);
			FD_SET(fd, &write_fds);
			FD_SET(fd, &error_fds);
			timeval tv;
			tv.tv_sec = HTTP_TIMEOUT_S;
			tv.tv_usec = 0;
			if(select(0, nullptr, &write_fds, &error_fds, &tv) > 0 && FD_ISSET(fd, &write_fds)) {
				int so_error = 0;
				int so_len = sizeof(so_error);
				getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*) &so_error, &so_len);
				if(so_error == 0)
					break;	// connected
			}
		}

		closesocket(fd);
		fd = INVALID_SOCKET;
	}
	freeaddrinfo(addr_res);

	if(fd == INVALID_SOCKET) {
		error = "connection failed (timeout or refused)";
		return -1;
	}

	// back to blocking for the rest - simpler read/write below, still timeout-guarded
	u_long non_blocking = 0;
	ioctlsocket(fd, FIONBIO, &non_blocking);

	DWORD timeout_ms = HTTP_TIMEOUT_S * 1000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*) &timeout_ms, sizeof(timeout_ms));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*) &timeout_ms, sizeof(timeout_ms));

	return (int) fd;
}
#else
bool RadioDNSResolver::QueryCNAME(const std::string& fqdn, std::string& target, std::string& error) {
	unsigned char answer[DNS_PACKET_BUF_SIZE];
	int len = res_query(fqdn.c_str(), ns_c_in, ns_t_cname, answer, sizeof(answer));
	if(len < 0) {
		error = (h_errno == HOST_NOT_FOUND) ? "not registered with RadioDNS (NXDOMAIN)" :
				(h_errno == NO_DATA) ? "no CNAME record (not registered with RadioDNS)" :
				std::string("DNS query failed (") + hstrerror(h_errno) + ")";
		return false;
	}

	ns_msg handle;
	if(ns_initparse(answer, len, &handle) < 0) {
		error = "malformed DNS response";
		return false;
	}

	for(int i = 0; i < ns_msg_count(handle, ns_s_an); i++) {
		ns_rr rr;
		if(ns_parserr(&handle, ns_s_an, i, &rr) < 0)
			continue;
		if(ns_rr_type(rr) != ns_t_cname)
			continue;

		char name_buf[NS_MAXDNAME];
		if(dn_expand(ns_msg_base(handle), ns_msg_end(handle), ns_rr_rdata(rr), name_buf, sizeof(name_buf)) < 0)
			continue;

		target = name_buf;
		return true;
	}

	error = "no CNAME record in DNS response";
	return false;
}

bool RadioDNSResolver::QuerySRV(const std::string& fqdn, std::string& target, int& port, std::string& error) {
	unsigned char answer[DNS_PACKET_BUF_SIZE];
	int len = res_query(fqdn.c_str(), ns_c_in, ns_t_srv, answer, sizeof(answer));
	if(len < 0) {
		error = (h_errno == HOST_NOT_FOUND || h_errno == NO_DATA) ?
				"Authoritative FQDN found, but no SRV record for this application" :
				std::string("DNS query failed (") + hstrerror(h_errno) + ")";
		return false;
	}

	ns_msg handle;
	if(ns_initparse(answer, len, &handle) < 0) {
		error = "malformed DNS response";
		return false;
	}

	// lowest SRV priority value wins (RFC 2782); weight is ignored (we only ever use one target)
	int best_priority = -1;
	for(int i = 0; i < ns_msg_count(handle, ns_s_an); i++) {
		ns_rr rr;
		if(ns_parserr(&handle, ns_s_an, i, &rr) < 0)
			continue;
		if(ns_rr_type(rr) != ns_t_srv)
			continue;

		const unsigned char *rdata = ns_rr_rdata(rr);
		if(ns_rr_rdlen(rr) < 6)
			continue;

		int priority = ns_get16(rdata);
		int rr_port = ns_get16(rdata + 4);

		char name_buf[NS_MAXDNAME];
		if(dn_expand(ns_msg_base(handle), ns_msg_end(handle), rdata + 6, name_buf, sizeof(name_buf)) < 0)
			continue;

		if(best_priority == -1 || priority < best_priority) {
			best_priority = priority;
			target = name_buf;
			port = rr_port;
		}
	}

	if(best_priority == -1) {
		error = "no usable SRV record in DNS response";
		return false;
	}
	return true;
}

int RadioDNSResolver::ConnectTCP(const std::string& host, int port, std::string& error) {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	char port_str[8];
	snprintf(port_str, sizeof(port_str), "%d", port);

	struct addrinfo *addr_res = nullptr;
	int gai_err = getaddrinfo(host.c_str(), port_str, &hints, &addr_res);
	if(gai_err != 0) {
		error = std::string("can't resolve host '") + host + "': " + gai_strerror(gai_err);
		return -1;
	}

	// non-blocking connect with a timeout, rather than risking a connect() call that hangs for
	// minutes on a filtered/unreachable host
	int fd = -1;
	for(struct addrinfo *rp = addr_res; rp; rp = rp->ai_next) {
		fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
		if(fd < 0)
			continue;

		int flags = fcntl(fd, F_GETFL, 0);
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);

		int conn_result = connect(fd, rp->ai_addr, rp->ai_addrlen);
		if(conn_result == 0)
			break;	// connected immediately (rare for TCP, but possible)

		if(errno == EINPROGRESS) {
			struct pollfd pfd = {fd, POLLOUT, 0};
			if(poll(&pfd, 1, HTTP_TIMEOUT_S * 1000) > 0) {
				int so_error = 0;
				socklen_t so_len = sizeof(so_error);
				getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &so_len);
				if(so_error == 0)
					break;	// connected
			}
		}

		close(fd);
		fd = -1;
	}
	freeaddrinfo(addr_res);

	if(fd < 0) {
		error = "connection failed (timeout or refused)";
		return -1;
	}

	// back to blocking for the rest - simpler read/write below, still timeout-guarded
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

	struct timeval tv;
	tv.tv_sec = HTTP_TIMEOUT_S;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	return fd;
}
#endif

namespace {

// --- system root certificates -----------------------------------------------------------------
// The SPI server advertised by _radiospi._tcp is required to serve over TLS (ETSI TS 102 818
// clause 10.2.2.3), so its certificate is actually validated - a certificate a real receiver would
// refuse is a finding, not a detail. That needs the system's root certificates, which OpenSSL only
// finds by itself on a system that installed it: the OpenSSL linked into EDIScope's Windows build
// (MSYS2) and into its macOS bundle (Homebrew) points at a directory of the build machine, absent
// on the user's. They are therefore looked up here, once, and shared by every TLS context.
X509_STORE *trust_store = nullptr;
bool trust_store_usable = false;
std::once_flag trust_store_once;

void LoadTrustStore() {
	trust_store = X509_STORE_new();
	if(!trust_store)
		return;

#ifdef _WIN32
	// Windows keeps no OpenSSL-style CA store: its own root store, through CryptoAPI
	int loaded = 0;
	if(HCERTSTORE system_store = CertOpenSystemStoreA(0, "ROOT")) {
		PCCERT_CONTEXT cert = nullptr;
		while((cert = CertEnumCertificatesInStore(system_store, cert)) != nullptr) {
			const unsigned char *der = cert->pbCertEncoded;
			if(X509 *x509 = d2i_X509(nullptr, &der, cert->cbCertEncoded)) {
				if(X509_STORE_add_cert(trust_store, x509) == 1)
					loaded++;
				X509_free(x509);
			}
		}
		CertCloseStore(system_store, 0);
	}
	trust_store_usable = loaded > 0;
#else
	// OpenSSL's own compiled-in locations first (right on a system that installed it), then the
	// usual ones - /etc/ssl/cert.pem being macOS' own, which the bundled OpenSSL doesn't know about
	const char *files[] = {
		X509_get_default_cert_file(),
		"/etc/ssl/certs/ca-certificates.crt",	// Debian, Ubuntu, Alpine
		"/etc/pki/tls/certs/ca-bundle.crt",		// Red Hat, Fedora
		"/etc/ssl/ca-bundle.pem",				// openSUSE
		"/etc/ssl/cert.pem",					// macOS, FreeBSD
	};
	for(const char *file : files) {
		if(file && access(file, R_OK) == 0 && X509_STORE_load_locations(trust_store, file, nullptr) == 1) {
			trust_store_usable = true;
			return;
		}
	}

	const char *dirs[] = {X509_get_default_cert_dir(), "/etc/ssl/certs", "/etc/pki/tls/certs"};
	for(const char *dir : dirs) {
		if(dir && access(dir, R_OK | X_OK) == 0 && X509_STORE_load_locations(trust_store, nullptr, dir) == 1) {
			trust_store_usable = true;
			return;
		}
	}
#endif
}

}	// anonymous namespace

bool RadioDNSResolver::IsTLSCertificateError(const std::string& error) {
	return error.rfind(TLS_CERT_ERROR_PREFIX, 0) == 0;
}

bool RadioDNSResolver::TLSTrustStoreAvailable() {
	std::call_once(trust_store_once, LoadTrustStore);
	return trust_store_usable;
}

bool RadioDNSResolver::ParseHttpResponse(const std::string& response, int& status, std::string& content_type, std::string& body, std::string& location, std::string& error) {
	if(response.empty()) {
		error = "no response from server (timeout?)";
		return false;
	}

	size_t header_end = response.find("\r\n\r\n");
	if(header_end == std::string::npos) {
		error = "malformed HTTP response (no header/body separator)";
		return false;
	}

	std::string header_block = response.substr(0, header_end);
	std::string rest = response.substr(header_end + 4);

	size_t status_line_end = header_block.find("\r\n");
	std::string status_line = header_block.substr(0, status_line_end);

	// "HTTP/1.1 200 OK"
	size_t sp1 = status_line.find(' ');
	if(sp1 == std::string::npos) {
		error = "malformed HTTP status line";
		return false;
	}
	size_t sp2 = status_line.find(' ', sp1 + 1);
	status = atoi(status_line.substr(sp1 + 1, sp2 == std::string::npos ? std::string::npos : sp2 - sp1 - 1).c_str());

	long content_length = -1;
	bool chunked = false;
	size_t pos = (status_line_end == std::string::npos ? header_block.size() : status_line_end) + 2;
	while(pos < header_block.size()) {
		size_t line_end = header_block.find("\r\n", pos);
		if(line_end == std::string::npos)
			line_end = header_block.size();
		std::string line = header_block.substr(pos, line_end - pos);
		pos = line_end + 2;

		size_t colon = line.find(':');
		if(colon == std::string::npos)
			continue;
		std::string key = line.substr(0, colon);
		std::string value = line.substr(colon + 1);
		size_t v_start = value.find_first_not_of(' ');
		value = v_start == std::string::npos ? "" : value.substr(v_start);

		std::transform(key.begin(), key.end(), key.begin(), ::tolower);

		if(key == "content-type")
			content_type = value;
		else if(key == "location")
			location = value;
		else if(key == "content-length")
			content_length = atol(value.c_str());
		else if(key == "transfer-encoding" && value.find("chunked") != std::string::npos)
			chunked = true;
	}

	if(chunked) {
		// minimal chunked-transfer decoding (RFC 7230 clause 4.1): a sequence of
		// <hex-size>\r\n<data>\r\n, terminated by a zero-size chunk
		std::string decoded;
		size_t p = 0;
		while(p < rest.size()) {
			size_t line_end = rest.find("\r\n", p);
			if(line_end == std::string::npos)
				break;
			size_t chunk_size = strtoul(rest.substr(p, line_end - p).c_str(), nullptr, 16);
			p = line_end + 2;
			if(chunk_size == 0)
				break;
			if(p + chunk_size > rest.size()) {
				error = "incomplete response (" + std::to_string(rest.size()) + " bytes received, a chunk goes further)";
				return false;
			}
			decoded.append(rest, p, chunk_size);
			p += chunk_size + 2;	// skip the chunk's own trailing CRLF
		}
		body = decoded;
	} else if(content_length >= 0) {
		// fewer bytes than announced: the connection stopped early (e.g. a timeout) - not a valid body
		if(rest.size() < (size_t) content_length) {
			error = "incomplete response (" + std::to_string(rest.size()) + " of " + std::to_string(content_length) + " bytes received)";
			return false;
		}
		body = rest.substr(0, (size_t) content_length);
	} else {
		// no Content-Length/chunked - what we already read (until the server closed the
		// connection, since the request asked for Connection: close) is the whole body
		body = rest;
	}

	return true;
}

bool RadioDNSResolver::HttpGet(const std::string& host, int port, const std::string& path, int& status, std::string& content_type, std::string& body, std::string& location, std::string& error) {
	int fd = ConnectTCP(host, port, error);
	if(fd < 0)
		return false;

	std::string request = "GET " + path + " HTTP/1.1\r\n"
			"Host: " + host + "\r\n"
			"User-Agent: EDIScope\r\n"
			"Accept: */*\r\n"
			"Connection: close\r\n"
			"\r\n";

	if(send(fd, request.c_str(), request.size(), 0) != (ssize_t) request.size()) {
		close(fd);
		error = "failed to send HTTP request to '" + host + "'";
		return false;
	}

	std::string response;
	char buf[8192];
	ssize_t n;
	while((n = recv(fd, buf, sizeof(buf), 0)) > 0)
		response.append(buf, n);
	close(fd);

	return ParseHttpResponse(response, status, content_type, body, location, error);
}

bool RadioDNSResolver::HttpsGet(const std::string& host, int port, const std::string& path, int& status, std::string& content_type, std::string& body, std::string& location, std::string& error, bool verify) {
	int fd = ConnectTCP(host, port, error);
	if(fd < 0)
		return false;

	SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
	if(!ctx) {
		close(fd);
		error = "failed to create TLS context";
		return false;
	}

	// nothing is checked without it: on a system with no root certificates at all, the caller is
	// told (TLSTrustStoreAvailable()) rather than every server being declared untrustworthy
	verify = verify && TLSTrustStoreAvailable();
	if(verify) {
		SSL_CTX_set1_verify_cert_store(ctx, trust_store);	// shared, reference-counted
		SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
	}

	SSL *ssl = SSL_new(ctx);
	SSL_set_fd(ssl, fd);
	SSL_set_tlsext_host_name(ssl, host.c_str());	// SNI - many hosts/CDNs need it to pick the right certificate/vhost
	if(verify) {
		// the certificate has to be this host's, not just a valid one (RFC 6125)
		SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
		SSL_set1_host(ssl, host.c_str());
	}

	bool ok = true;
	std::string response;

	int connect_result = SSL_connect(ssl);
	if(connect_result != 1) {
		// OpenSSL's own error if it has one; else the socket's: its receive timeout, most often - which
		// OpenSSL 3 reports as "want read" (the socket is blocking, so that is all it can mean)
		unsigned long ssl_error = ERR_get_error();
		int ssl_reason = SSL_get_error(ssl, connect_result);
		long verify_result = SSL_get_verify_result(ssl);
#ifdef _WIN32
		bool timed_out = WSAGetLastError() == WSAETIMEDOUT;
#else
		bool timed_out = errno == EAGAIN || errno == EWOULDBLOCK;
#endif
		if(verify && verify_result != X509_V_OK) {
			// what the handshake actually broke on: an expired, self-signed, wrong-host, ...
			// certificate - the one thing the server itself has to fix
			error = std::string(TLS_CERT_ERROR_PREFIX) + " " + X509_verify_cert_error_string(verify_result);
		} else if(ssl_error) {
			char err_buf[256];
			ERR_error_string_n(ssl_error, err_buf, sizeof(err_buf));
			error = std::string("TLS handshake failed: ") + err_buf;
		} else if(ssl_reason == SSL_ERROR_WANT_READ || ssl_reason == SSL_ERROR_WANT_WRITE || (ssl_reason == SSL_ERROR_SYSCALL && timed_out)) {
			error = "TLS handshake failed: timeout (no answer within " + std::to_string(HTTP_TIMEOUT_S) + " s)";
		} else if(ssl_reason == SSL_ERROR_SYSCALL || ssl_reason == SSL_ERROR_ZERO_RETURN) {
			error = "TLS handshake failed: connection closed by the server";
		} else {
			error = "TLS handshake failed (SSL error " + std::to_string(ssl_reason) + ")";
		}
		ok = false;
	}

	if(ok) {
		std::string request = "GET " + path + " HTTP/1.1\r\n"
				"Host: " + host + "\r\n"
				"User-Agent: EDIScope\r\n"
				"Accept: */*\r\n"
				"Connection: close\r\n"
				"\r\n";

		if(SSL_write(ssl, request.c_str(), (int) request.size()) <= 0) {
			error = "failed to send HTTPS request to '" + host + "'";
			ok = false;
		}
	}

	if(ok) {
		char buf[8192];
		int n;
		while((n = SSL_read(ssl, buf, sizeof(buf))) > 0)
			response.append(buf, n);
	}

	SSL_shutdown(ssl);
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	close(fd);

	if(!ok)
		return false;

	return ParseHttpResponse(response, status, content_type, body, location, error);
}

bool RadioDNSResolver::HttpGetUrl(const std::string& url, int& status, std::string& content_type, std::string& body, std::string& error, std::string *final_url, bool verify_tls) {
	static const std::string PREFIX_HTTP = "http://";
	static const std::string PREFIX_HTTPS = "https://";

	std::string current_url = url;
	for(int redirects = 0;; redirects++) {
		bool is_https;
		std::string rest;
		int default_port;
		if(current_url.compare(0, PREFIX_HTTPS.size(), PREFIX_HTTPS) == 0) {
			is_https = true;
			rest = current_url.substr(PREFIX_HTTPS.size());
			default_port = 443;
		} else if(current_url.compare(0, PREFIX_HTTP.size(), PREFIX_HTTP) == 0) {
			is_https = false;
			rest = current_url.substr(PREFIX_HTTP.size());
			default_port = 80;
		} else {
			error = "unsupported URL scheme in '" + current_url + "'";
			return false;
		}

		size_t slash = rest.find('/');
		std::string host_port = slash == std::string::npos ? rest : rest.substr(0, slash);
		std::string path = slash == std::string::npos ? "/" : rest.substr(slash);

		std::string host = host_port;
		int port = default_port;
		size_t colon = host_port.find(':');
		if(colon != std::string::npos) {
			host = host_port.substr(0, colon);
			port = atoi(host_port.substr(colon + 1).c_str());
		}

		if(host.empty() || port <= 0) {
			error = "malformed URL '" + current_url + "'";
			return false;
		}

		std::string location;
		content_type.clear();
		body.clear();
		bool ok = is_https ? HttpsGet(host, port, path, status, content_type, body, location, error, verify_tls) :
				HttpGet(host, port, path, status, content_type, body, location, error);
		if(final_url)
			*final_url = current_url;
		bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
		if(!ok || !redirect || location.empty())
			return ok;

		if(redirects == HTTP_MAX_REDIRECTS) {
			error = "too many redirects (more than " + std::to_string(HTTP_MAX_REDIRECTS) + ")";
			return false;
		}

		// the Location: absolute, scheme-relative ("//host/path"), absolute path or relative path
		std::string scheme = is_https ? PREFIX_HTTPS : PREFIX_HTTP;
		if(location.compare(0, PREFIX_HTTP.size(), PREFIX_HTTP) == 0 || location.compare(0, PREFIX_HTTPS.size(), PREFIX_HTTPS) == 0)
			current_url = location;
		else if(location.compare(0, 2, "//") == 0)
			current_url = scheme.substr(0, scheme.size() - 2) + location;
		else if(location[0] == '/')
			current_url = scheme + host_port + location;
		else
			current_url = scheme + host_port + path.substr(0, path.rfind('/') + 1) + location;
	}
}

namespace {

// --- shared fetches -----------------------------------------------------------------
// The services of an ensemble are resolved at the same time, and those of a provider share its
// SI.xml and often logos: each URL is fetched once - by whichever resolution asks first, the others
// waiting for it - and its result shared for HTTP_SHARE_S (failures aren't kept), with at most
// HTTP_PER_HOST fetches at once towards a server. Fetching the same files over and over, all at
// once, got TLS handshakes to time out, hence logos missing.
struct HTTP_FETCH {
	bool ok = false;
	int status = 0;
	std::string content_type;
	std::string body;
	std::string error;
	std::string final_url;
};

// one of the HTTP_PER_HOST fetch slots of a server, held while in scope
class HostSlot {
	static std::mutex mutex;
	static std::condition_variable freed;
	static std::map<std::string, int> used;
	std::string host;
public:
	HostSlot(const std::string& url) {
		// the server: what is between "://" and the next "/"
		size_t start = url.find("://");
		start = start == std::string::npos ? 0 : start + 3;
		host = url.substr(start, url.find('/', start) - start);
		std::unique_lock<std::mutex> lock(mutex);
		freed.wait(lock, [this]() {return used[host] < HTTP_PER_HOST;});
		used[host]++;
	}
	~HostSlot() {
		std::lock_guard<std::mutex> lock(mutex);
		if(--used[host] == 0)
			used.erase(host);
		freed.notify_all();
	}
};
std::mutex HostSlot::mutex;
std::condition_variable HostSlot::freed;
std::map<std::string, int> HostSlot::used;

HTTP_FETCH FetchWithRetry(const std::string& url, bool verify_tls) {
	HTTP_FETCH result;
	for(int attempt = 0; attempt < HTTP_ATTEMPTS; attempt++) {
		if(attempt)
			std::this_thread::sleep_for(std::chrono::milliseconds(HTTP_RETRY_DELAY_MS << (attempt - 1)));
		HostSlot slot(url);	// (a redirect is most often to the same server, e.g. http:// to https://)
		result = HTTP_FETCH();
		result.ok = RadioDNSResolver::HttpGetUrl(url, result.status, result.content_type, result.body, result.error, &result.final_url, verify_tls);
		// a rejected certificate is the server's own answer, not a passing failure: asking again
		// would only repeat it
		if(verify_tls && RadioDNSResolver::IsTLSCertificateError(result.error))
			break;
		if(result.ok && result.status < 500)
			break;
	}
	return result;
}

std::mutex shared_fetches_mutex;
std::map<std::string, std::pair<std::chrono::steady_clock::time_point, std::shared_future<HTTP_FETCH>>> shared_fetches;

HTTP_FETCH SharedFetch(const std::string& url, bool verify_tls = false) {
	// a validated fetch and an unvalidated one of the same URL aren't the same fetch
	const std::string key = (verify_tls ? "verified " : "") + url;
	std::promise<HTTP_FETCH> promise;
	std::shared_future<HTTP_FETCH> future;
	bool fetch_here = false;
	{
		std::lock_guard<std::mutex> lock(shared_fetches_mutex);
		std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		for(auto it = shared_fetches.begin(); it != shared_fetches.end();) {
			bool done = it->second.second.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
			if(done && now - it->second.first > std::chrono::seconds(HTTP_SHARE_S))
				it = shared_fetches.erase(it);
			else
				++it;
		}
		auto it = shared_fetches.find(key);
		if(it != shared_fetches.end()) {
			future = it->second.second;
		} else {
			future = promise.get_future().share();
			shared_fetches[key] = std::make_pair(now, future);
			fetch_here = true;
		}
	}
	if(!fetch_here)
		return future.get();

	HTTP_FETCH result = FetchWithRetry(url, verify_tls);
	promise.set_value(result);
	std::lock_guard<std::mutex> lock(shared_fetches_mutex);
	auto it = shared_fetches.find(key);
	if(it != shared_fetches.end()) {
		if(!result.ok || result.status != 200)
			shared_fetches.erase(it);	// a failure: asked again next time
		else
			it->second.first = std::chrono::steady_clock::now();	// shared from now on
	}
	return result;
}

// a <serviceProvider> or <service> element shares the same child structure for the fields we care
// about (ETSI TS 102 818 clause 5.2.2.1/5.2.2.2) - only <service> additionally carries <bearer>s
void ExtractSIService(const XMLNode& node, RDNS_XML_SERVICE& out) {
	if(const XMLNode *n = node.FindChild("shortName")) out.short_name = n->text;
	if(const XMLNode *n = node.FindChild("mediumName")) out.medium_name = n->text;
	if(const XMLNode *n = node.FindChild("longName")) out.long_name = n->text;

	for(const XMLNode *md : node.FindChildren("mediaDescription")) {
		if(out.short_description.empty())
			if(const XMLNode *n = md->FindChild("shortDescription"))
				out.short_description = n->text;
		if(out.long_description.empty())
			if(const XMLNode *n = md->FindChild("longDescription"))
				out.long_description = n->text;

		if(const XMLNode *n = md->FindChild("multimedia")) {
			std::string url = n->Attr("url");
			if(!url.empty()) {
				RDNS_XML_LOGO logo;
				logo.url = url;
				logo.type = n->Attr("type");
				logo.width = atoi(n->Attr("width", "0").c_str());
				logo.height = atoi(n->Attr("height", "0").c_str());
				logo.mime = n->Attr("mimeValue");
				out.logos.push_back(logo);
			}
		}
	}

	for(const XMLNode *b : node.FindChildren("bearer")) {
		RDNS_XML_BEARER bearer;
		bearer.id = b->Attr("id");
		bearer.cost = b->Attr("cost");
		bearer.bitrate = b->Attr("bitrate");
		// seen in the wild as both "mimevalue" and "mimeValue" depending on the SI generator
		bearer.mime = b->Attr("mimevalue", b->Attr("mimeValue"));
		if(!bearer.id.empty())
			out.bearers.push_back(bearer);
	}
}

// what one SI.xml says about a service provider or a service, as a single comparable string: the
// names, the descriptions, the logos and the bearers, the logo URLs without their scheme. Used to
// compare the documents served by the two SPI transports (see Resolve()), where anything else
// would differ for legitimate reasons
std::string ServiceFingerprint(const RDNS_XML_SERVICE& service) {
	std::vector<std::string> items;
	for(const RDNS_XML_LOGO& logo : service.logos) {
		std::string url = logo.url;
		for(const std::string& scheme : {std::string("http://"), std::string("https://")})
			if(url.compare(0, scheme.size(), scheme) == 0)
				url = url.substr(scheme.size());
		items.push_back("logo|" + logo.type + "|" + std::to_string(logo.width) + "x" + std::to_string(logo.height) + "|" + logo.mime + "|" + url);
	}
	for(const RDNS_XML_BEARER& bearer : service.bearers)
		items.push_back("bearer|" + bearer.id + "|" + bearer.cost + "|" + bearer.bitrate + "|" + bearer.mime);
	std::sort(items.begin(), items.end());	// the order they are listed in needn't match

	std::string fingerprint = service.short_name + "\n" + service.medium_name + "\n" + service.long_name + "\n" +
			service.short_description + "\n" + service.long_description + "\n";
	for(const std::string& item : items)
		fingerprint += item + "\n";
	return fingerprint;
}

}	// anonymous namespace

bool RadioDNSResolver::ParseSIXml(const std::string& xml, const std::string& own_bearer_uri, RDNS_XML_SERVICE& out_provider, RDNS_XML_SERVICE& out_service, bool& out_service_matched) {
	out_service_matched = false;

	XMLNode root;
	if(!XMLParser::Parse(xml, root) || root.tag != "serviceInformation")
		return false;

	const XMLNode *services_node = root.FindChild("services");
	if(!services_node)
		return false;

	if(const XMLNode *provider_node = services_node->FindChild("serviceProvider"))
		ExtractSIService(*provider_node, out_provider);

	for(const XMLNode *service_node : services_node->FindChildren("service")) {
		RDNS_XML_SERVICE service;
		ExtractSIService(*service_node, service);

		bool is_own = false;
		for(const RDNS_XML_BEARER& bearer : service.bearers)
			if(strcasecmp(bearer.id.c_str(), own_bearer_uri.c_str()) == 0)
				is_own = true;

		if(is_own) {
			out_service = service;
			out_service_matched = true;
			break;
		}
	}

	return true;
}

bool RadioDNSResolver::FetchLogo(RDNS_XML_LOGO& logo) {
	HTTP_FETCH fetch = SharedFetch(logo.url);
	if(!fetch.ok || fetch.status != 200) {
		logo.data.clear();
		return false;
	}
	logo.data.assign(fetch.body.begin(), fetch.body.end());
	return true;
}

void RadioDNSResolver::ResolveSPIBranch(RDNS_SPI_BRANCH& branch, const std::string& authoritative_fqdn, const std::string& own_bearer_uri) {
	// ETSI TS 102 818 clause 10.2.2.1: "The present document defines two DNS SRV service names:
	// for application servers not supporting TLS: radioepg; for application servers requiring
	// TLS: radiospi."
	branch.srv.attempted = true;
	branch.srv.success = QuerySRV(std::string(branch.tls ? "_radiospi._tcp." : "_radioepg._tcp.") + authoritative_fqdn,
			branch.srv_target, branch.srv_port, branch.srv.detail);
	if(branch.srv.success)
		branch.srv.detail = "SPI server: " + branch.srv_target + ":" + std::to_string(branch.srv_port);
	else
		return;

	// clauses 10.2.2.2 and 10.2.2.3: the same path on both transports, only the scheme differs -
	// redirects followed (some providers redirect their legacy HTTP server to https://)
	branch.http.attempted = true;
	std::string si_url = std::string(branch.tls ? "https://" : "http://") + branch.srv_target + ":" + std::to_string(branch.srv_port) + "/radiodns/spi/3.1/SI.xml";
	// a server that advertises _radiospi._tcp requires TLS: its certificate is validated, as a
	// receiver would (the legacy transport is plain HTTP, there is nothing to validate there)
	bool verify = branch.tls;
	HTTP_FETCH si_fetch = SharedFetch(si_url, verify);
	branch.http_status = si_fetch.status;
	branch.http_content_type = si_fetch.content_type;
	branch.si_xml = si_fetch.body;
	branch.http.detail = si_fetch.error;
	branch.tls_unverified = verify && !TLSTrustStoreAvailable();

	std::string redirected = si_fetch.final_url != si_url ? ", redirected to " + si_fetch.final_url : "";
	std::string unverified = branch.tls_unverified ? ", certificate not verified (no root certificates on this system)" : "";
	if(si_fetch.ok && branch.http_status == 200) {
		branch.http.success = true;
		branch.http.detail = "HTTP 200 OK, " + std::to_string(branch.si_xml.size()) + " bytes (" + branch.http_content_type + ")" + redirected + unverified;
	} else if(si_fetch.ok) {
		branch.http.success = false;
		branch.http.detail = "HTTP " + std::to_string(branch.http_status) + " (expected 200)" + redirected;
	} else if(!redirected.empty()) {
		branch.http.detail += redirected;
	}
	// else: branch.http.detail was already set by HttpGetUrl() to the connection/protocol error
	// (after the last attempt, see FetchWithRetry)

	if(!branch.http.success)
		return;

	// what the document actually holds: a receiver needs it well-formed, listing this very
	// service, and its logos reachable - anything less and the service has no usable SPI here
	branch.si.attempted = true;
	branch.si_parsed = ParseSIXml(branch.si_xml, own_bearer_uri, branch.si_provider, branch.si_service, branch.si_service_matched);
	if(!branch.si_parsed) {
		branch.si.detail = "not a well-formed <serviceInformation> document (ETSI TS 102 818)";
		return;
	}
	if(!branch.si_service_matched) {
		branch.si.detail = "no <service> of this SI.xml carries this service's bearer (" + own_bearer_uri + ")";
		return;
	}

	int logos = 0, logos_failed = 0;
	for(std::vector<RDNS_XML_LOGO> *list : {&branch.si_service.logos, &branch.si_provider.logos}) {
		for(RDNS_XML_LOGO& logo : *list) {
			if(FetchLogo(logo))
				logos++;
			else
				logos_failed++;
		}
	}
	if(branch.si_service.logos.empty()) {
		branch.si.detail = "this service found, but it carries no logo (<multimedia>)";
		return;
	}
	if(logos_failed) {
		branch.si.detail = "this service found, but " + std::to_string(logos_failed) + " of its " +
				std::to_string(logos + logos_failed) + " logos couldn't be fetched";
		return;
	}

	branch.si.success = true;
	branch.si.detail = "this service found, " + std::to_string(logos) + (logos == 1 ? " logo" : " logos") + " fetched";
}

RDNS_RESULT RadioDNSResolver::Resolve(int ecc, int eid, uint32_t sid, bool sid_32bit, int scids) {
	RDNS_RESULT result;

	result.gcc = DeriveGCC(ecc, sid, sid_32bit);
	if(result.gcc.empty()) {
		result.cname.attempted = true;
		result.cname.detail = "can't derive the GCC (ETSI TS 103 270 Annex A.1): this service's ECC isn't known yet";
		return result;
	}

	result.fqdn = BuildDABFQDN(result.gcc, eid, sid, sid_32bit, scids);

	result.cname.attempted = true;
	result.cname.success = QueryCNAME(result.fqdn, result.authoritative_fqdn, result.cname.detail);
	if(result.cname.success)
		result.cname.detail = "Authoritative FQDN: " + result.authoritative_fqdn;
	else
		return result;

	// both SPI transports, independently: a provider advertising only one of the two supports
	// RadioDNS only partly, which is exactly what this is meant to show
	std::string own_bearer_uri = BuildDABBearerURI(result.gcc, eid, sid, sid_32bit, scids);
	ResolveSPIBranch(result.tls, result.authoritative_fqdn, own_bearer_uri);
	ResolveSPIBranch(result.legacy, result.authoritative_fqdn, own_bearer_uri);

	// The same service described differently depending on how a receiver reaches it. The two
	// documents are never byte-identical in practice, and needn't be: the creationTime is stamped
	// at each request, and a provider doing it right serves its logo URLs in the scheme of the
	// transport the document came over (seen on the BBC's). What has to agree is what they say
	// about this service and its provider.
	result.si_differs = result.tls.Fetched() && result.legacy.Fetched() &&
			(ServiceFingerprint(result.tls.si_provider) + ServiceFingerprint(result.tls.si_service) !=
			 ServiceFingerprint(result.legacy.si_provider) + ServiceFingerprint(result.legacy.si_service) ||
			 result.tls.si_service_matched != result.legacy.si_service_matched);

	return result;
}
