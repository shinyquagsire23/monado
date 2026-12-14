// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native TLS 1.3 + HTTP/2 `Frames` gRPC client & OLED burn-in safety
 *         controller for XREAL Aura (`3318:043a` Halo mode).
 * @ingroup drv_xreal_aura
 */

#include "aura_internal.h"
#include "aura_interface.h"

#include "xrt/xrt_config_os.h"

#include "util/u_debug.h"
#include "util/u_logging.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Self-signed `Leopard Android XR Root CA` extracted from `libframes_host_service.dylib.so`.
static const char kLeopardRootCaPem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDZDCCAkygAwIBAgIBADANBgkqhkiG9w0BAQsFADBCMRswGQYDVQQKDBJMZW9w\n"
    "YXJkIEFuZHJvaWQgWFIxIzAhBgNVBAMMGkxlb3BhcmQgQW5kcm9pZCBYUiBSb290\n"
    "IENBMCAXDTcwMDEwMTAwMDAwMFoYDzIwNzAwMTAxMDAwMDAwWjBCMRswGQYDVQQK\n"
    "DBJMZW9wYXJkIEFuZHJvaWQgWFIxIzAhBgNVBAMMGkxlb3BhcmQgQW5kcm9pZCBY\n"
    "UiBSb290IENBMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAymT7N07g\n"
    "a9srhkmL75mdYDbnx26n/ymlkNzlutxAaX/HOlKzCSlZ9r1CIS2QG+83WVGOL5jl\n"
    "0s7pNY8MixL0fnhscY9rvGzSm9PSv6Z752EUz+czsyafpQ1JNrGVGK2rWDIWyR9n\n"
    "5RiaMMdAaOEPLz+VaOHFjWt3guJAztINO/UyIQi1lldbMGndR2aNRBQ3DLXpJjyQ\n"
    "u31JVuLgXcQGenlVWF7OT7Uqsj4dC+uRWdP8WDewdZZoPPQ61TzRq4n8XLLhcXgW\n"
    "Igj9BlGCTYZ0mPEe3UGJIURlDN6bul2tE3lbHwt8sJnBFqZhaFtgTeV86dM47ooQ\n"
    "OQZ4G4S/qtUEyQIDAQABo2MwYTAfBgNVHSMEGDAWgBT+fUzlvpgMk0n4nfmzrlUR\n"
    "llpC5TAPBgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBBjAdBgNVHQ4EFgQU\n"
    "/n1M5b6YDJNJ+J35s65VEZZaQuUwDQYJKoZIhvcNAQELBQADggEBAEIBXPAiH4lV\n"
    "wN6eYIU9q7xKbNkfddIi+2aPDWJxoBXUroYyp2B7n4z5YvkqhmKtqQxlemJkkSa3\n"
    "HEkIlTI5ssNY2vGcDQyuqGIoohDJOSPeGNzi8aWWv+nnRfZxDqCb0kw9DquuvxDK\n"
    "zyjxDYZlJwur/xaM4Pbvs51UlZuEm+QxLyA3N2EQaVSspvPEtthQgUf7J/Imk0d4\n"
    "A8jQPa94J/gwOxrjn/3A0A1+euKLY60UlrkPditQQxrIy5kHGtNqHteq6pSv9CKP\n"
    "MWm6G/UpgJ19Wy//506LZ1K6c2wCzYN35Nye9gztz1elsbTgLDn3G9StkMvs6AMX\n"
    "eg1VmeBPEOs=\n"
    "-----END CERTIFICATE-----\n";

static const uint8_t kH2Preface[24] = {
    'P', 'R', 'I', ' ', '*', ' ', 'H', 'T', 'T', 'P', '/', '2',
    '.', '0', '\r', '\n', '\r', '\n', 'S', 'M', '\r', '\n', '\r', '\n',
};

enum H2FrameType : uint8_t
{
	H2_DATA = 0x0,
	H2_HEADERS = 0x1,
	H2_PRIORITY = 0x2,
	H2_RST_STREAM = 0x3,
	H2_SETTINGS = 0x4,
	H2_PUSH_PROMISE = 0x5,
	H2_PING = 0x6,
	H2_GOAWAY = 0x7,
	H2_WINDOW_UPDATE = 0x8,
	H2_CONTINUATION = 0x9,
};

static constexpr uint8_t H2_FLAG_END_STREAM = 0x01;
static constexpr uint8_t H2_FLAG_ACK = 0x01;
static constexpr uint8_t H2_FLAG_END_HEADERS = 0x04;
static constexpr uint8_t H2_FLAG_PADDED = 0x08;

// ---------------------------------------------------------------------------
// Minimal Protobuf Wire Encoder / Decoder
// ---------------------------------------------------------------------------

static void
pb_put_varint(std::vector<uint8_t> &out, uint64_t v)
{
	while (v >= 0x80) {
		out.push_back(static_cast<uint8_t>((v & 0x7F) | 0x80));
		v >>= 7;
	}
	out.push_back(static_cast<uint8_t>(v));
}

static void
pb_put_tag(std::vector<uint8_t> &out, uint32_t field_no, uint32_t wire_type)
{
	pb_put_varint(out, (static_cast<uint64_t>(field_no) << 3) | (wire_type & 0x7));
}

static void
pb_put_uint(std::vector<uint8_t> &out, uint32_t field_no, uint64_t v)
{
	pb_put_tag(out, field_no, 0);
	pb_put_varint(out, v);
}

static void
pb_put_bytes(std::vector<uint8_t> &out, uint32_t field_no, const void *data, size_t len)
{
	pb_put_tag(out, field_no, 2);
	pb_put_varint(out, len);
	const uint8_t *p = static_cast<const uint8_t *>(data);
	out.insert(out.end(), p, p + len);
}

static void
pb_put_msg(std::vector<uint8_t> &out, uint32_t field_no, const std::vector<uint8_t> &sub)
{
	pb_put_bytes(out, field_no, sub.data(), sub.size());
}

static void
pb_put_str(std::vector<uint8_t> &out, uint32_t field_no, const char *s)
{
	pb_put_bytes(out, field_no, s, std::strlen(s));
}

struct PbReader
{
	const uint8_t *p;
	const uint8_t *end;

	bool
	eof() const
	{
		return p >= end;
	}

	bool
	read_varint(uint64_t &out)
	{
		out = 0;
		int shift = 0;
		while (p < end && shift < 64) {
			uint8_t b = *p++;
			out |= static_cast<uint64_t>(b & 0x7F) << shift;
			if ((b & 0x80) == 0) {
				return true;
			}
			shift += 7;
		}
		return false;
	}

	bool
	read_fixed32(uint32_t &out)
	{
		if (end - p < 4) {
			return false;
		}
		std::memcpy(&out, p, 4);
		p += 4;
		return true;
	}

	bool
	read_fixed64(uint64_t &out)
	{
		if (end - p < 8) {
			return false;
		}
		std::memcpy(&out, p, 8);
		p += 8;
		return true;
	}

	bool
	read_len(const uint8_t *&sub_p, size_t &sub_len)
	{
		uint64_t l = 0;
		if (!read_varint(l) || static_cast<uint64_t>(end - p) < l) {
			return false;
		}
		sub_p = p;
		sub_len = static_cast<size_t>(l);
		p += sub_len;
		return true;
	}

	bool
	skip(uint32_t wire_type)
	{
		uint64_t dummy64 = 0;
		uint32_t dummy32 = 0;
		const uint8_t *sp = nullptr;
		size_t sl = 0;
		switch (wire_type) {
		case 0: return read_varint(dummy64);
		case 1: return read_fixed64(dummy64);
		case 2: return read_len(sp, sl);
		case 5: return read_fixed32(dummy32);
		default: return false;
		}
	}
};

// ---------------------------------------------------------------------------
// Minimal HPACK Request Header Encoder
// ---------------------------------------------------------------------------

static void
hpack_put_int(std::vector<uint8_t> &out, size_t val, int prefix_bits, uint8_t high_mask)
{
	size_t limit = (static_cast<size_t>(1) << prefix_bits) - 1;
	if (val < limit) {
		out.push_back(static_cast<uint8_t>(high_mask | val));
		return;
	}
	out.push_back(static_cast<uint8_t>(high_mask | limit));
	val -= limit;
	while (val >= 128) {
		out.push_back(static_cast<uint8_t>((val & 0x7F) | 0x80));
		val >>= 7;
	}
	out.push_back(static_cast<uint8_t>(val));
}

static void
hpack_put_str(std::vector<uint8_t> &out, const char *s)
{
	size_t len = std::strlen(s);
	hpack_put_int(out, len, 7, 0x00);
	out.insert(out.end(), reinterpret_cast<const uint8_t *>(s), reinterpret_cast<const uint8_t *>(s) + len);
}

static std::vector<uint8_t>
hpack_encode_start_streaming_headers(const char *authority)
{
	const std::pair<const char *, const char *> hdrs[] = {
	    {":method", "POST"},
	    {":scheme", "https"},
	    {":path", "/frames.service.Frames/StartStreaming"},
	    {":authority", authority},
	    {"content-type", "application/grpc"},
	    {"te", "trailers"},
	    {"grpc-accept-encoding", "identity"},
	    {"user-agent", "monado-aura-macos/1.0"},
	};
	std::vector<uint8_t> out;
	for (const auto &kv : hdrs) {
		out.push_back(0x00); // Literal Header Field without Indexing — New Name
		hpack_put_str(out, kv.first);
		hpack_put_str(out, kv.second);
	}
	return out;
}

// ---------------------------------------------------------------------------
// macOS CDC-NCM IPv6 Link-Local Endpoint Discovery
// ---------------------------------------------------------------------------

struct DiscoveredEndpoint
{
	std::string addr_str; // e.g. "fe80::fed2:b6ff:fead:cc6a" or "127.0.0.1"
	std::string iface;    // e.g. "en21"
	uint32_t scope_id = 0;
	uint16_t port = 50052;
	bool is_ipv6 = true;
};

#ifdef __APPLE__
static std::string
cfstring_to_std(CFStringRef s)
{
	if (!s) {
		return {};
	}
	char buf[256] = {};
	if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8)) {
		return std::string(buf);
	}
	return {};
}

static void
find_xreal_iokit_ncm(std::vector<std::string> &out_ifaces, std::vector<std::string> &out_mac_hex)
{
	CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
	if (!match) {
		return;
	}
	io_iterator_t iter = 0;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
		return;
	}

	io_service_t dev = 0;
	while ((dev = IOIteratorNext(iter)) != 0) {
		int vid = 0;
		int pid = 0;
		CFTypeRef vid_cf = IORegistryEntryCreateCFProperty(dev, CFSTR("idVendor"), kCFAllocatorDefault, 0);
		CFTypeRef pid_cf = IORegistryEntryCreateCFProperty(dev, CFSTR("idProduct"), kCFAllocatorDefault, 0);
		if (vid_cf && CFGetTypeID(vid_cf) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)vid_cf, kCFNumberIntType, &vid);
		}
		if (pid_cf && CFGetTypeID(pid_cf) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)pid_cf, kCFNumberIntType, &pid);
		}
		if (vid_cf) {
			CFRelease(vid_cf);
		}
		if (pid_cf) {
			CFRelease(pid_cf);
		}

		if (vid == XREAL_AURA_VID && pid == XREAL_AURA_PID) {
			// Walk descendants in kIOServicePlane to collect any BSD Name (`enX`) and USB MAC strings.
			io_iterator_t child_iter = 0;
			if (IORegistryEntryCreateIterator(dev, kIOServicePlane, kIORegistryIterateRecursively,
			                                  &child_iter) == KERN_SUCCESS) {
				io_registry_entry_t child = 0;
				while ((child = IOIteratorNext(child_iter)) != 0) {
					CFTypeRef bsd_cf = IORegistryEntryCreateCFProperty(
					    child, CFSTR("BSD Name"), kCFAllocatorDefault, 0);
					if (bsd_cf && CFGetTypeID(bsd_cf) == CFStringGetTypeID()) {
						std::string bsd = cfstring_to_std((CFStringRef)bsd_cf);
						if (bsd.rfind("en", 0) == 0 &&
						    std::find(out_ifaces.begin(), out_ifaces.end(), bsd) ==
						        out_ifaces.end()) {
							out_ifaces.push_back(bsd);
						}
					}
					if (bsd_cf) {
						CFRelease(bsd_cf);
					}

					CFTypeRef mac_cf = IORegistryEntryCreateCFProperty(
					    child, CFSTR("IOMACAddress"), kCFAllocatorDefault, 0);
					if (mac_cf && CFGetTypeID(mac_cf) == CFDataGetTypeID() &&
					    CFDataGetLength((CFDataRef)mac_cf) == 6) {
						const uint8_t *b = CFDataGetBytePtr((CFDataRef)mac_cf);
						char hex[16];
						std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x", b[0], b[1],
						              b[2], b[3], b[4], b[5]);
						out_mac_hex.emplace_back(hex);
					}
					if (mac_cf) {
						CFRelease(mac_cf);
					}
					IOObjectRelease(child);
				}
				IOObjectRelease(child_iter);
			}
		}
		IOObjectRelease(dev);
	}
	IOObjectRelease(iter);
}

static void
trigger_ipv6_multicast_probe(uint32_t scope_id)
{
	int s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0) {
		return;
	}
	struct sockaddr_in6 dst = {};
	dst.sin6_len = sizeof(dst);
	dst.sin6_family = AF_INET6;
	dst.sin6_port = htons(9);
	dst.sin6_scope_id = scope_id;
	::inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr);
	uint8_t byte = 0;
	(void)::sendto(s, &byte, 1, MSG_DONTWAIT, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst));
	::close(s);
}

static void
collect_ndp_neighbors(uint32_t target_scope_id,
                      const std::set<std::string> &local_addrs,
                      std::vector<std::string> &out_peers)
{
	int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET6, NET_RT_FLAGS, RTF_LLINFO};
	size_t needed = 0;
	if (::sysctl(mib, 6, nullptr, &needed, nullptr, 0) < 0 || needed == 0) {
		return;
	}
	std::vector<uint8_t> buf(needed);
	if (::sysctl(mib, 6, buf.data(), &needed, nullptr, 0) < 0) {
		return;
	}

	size_t off = 0;
	while (off + sizeof(struct rt_msghdr) <= needed) {
		const auto *rtm = reinterpret_cast<const struct rt_msghdr *>(buf.data() + off);
		if (rtm->rtm_msglen == 0 || off + rtm->rtm_msglen > needed) {
			break;
		}
		if (rtm->rtm_index == target_scope_id) {
			const auto *sin6 = reinterpret_cast<const struct sockaddr_in6 *>(rtm + 1);
			if (sin6->sin6_family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
				struct in6_addr clean = sin6->sin6_addr;
				// Clear embedded KAME scope id in s6_addr[2..3]
				clean.s6_addr[2] = 0;
				clean.s6_addr[3] = 0;
				if (!IN6_IS_ADDR_MULTICAST(&clean)) {
					char str[INET6_ADDRSTRLEN] = {};
					if (::inet_ntop(AF_INET6, &clean, str, sizeof(str))) {
						std::string s(str);
						if (local_addrs.count(s) == 0 &&
						    std::find(out_peers.begin(), out_peers.end(), s) ==
						        out_peers.end()) {
							out_peers.push_back(s);
						}
					}
				}
			}
		}
		off += rtm->rtm_msglen;
	}
}
#endif // __APPLE__

static std::string
eui64_from_mac_bytes(const uint8_t mac[6])
{
	uint8_t b0 = mac[0] ^ 0x02;
	struct in6_addr a = {};
	a.s6_addr[0] = 0xfe;
	a.s6_addr[1] = 0x80;
	a.s6_addr[8] = b0;
	a.s6_addr[9] = mac[1];
	a.s6_addr[10] = mac[2];
	a.s6_addr[11] = 0xff;
	a.s6_addr[12] = 0xfe;
	a.s6_addr[13] = mac[3];
	a.s6_addr[14] = mac[4];
	a.s6_addr[15] = mac[5];
	char str[INET6_ADDRSTRLEN] = {};
	::inet_ntop(AF_INET6, &a, str, sizeof(str));
	return std::string(str);
}

static int
connect_tcp_endpoint(const DiscoveredEndpoint &ep, int timeout_ms)
{
	int fd = -1;
	if (ep.is_ipv6) {
		struct sockaddr_in6 sa = {};
		sa.sin6_family = AF_INET6;
		sa.sin6_port = htons(ep.port);
		sa.sin6_scope_id = ep.scope_id;
		if (::inet_pton(AF_INET6, ep.addr_str.c_str(), &sa.sin6_addr) != 1) {
			return -1;
		}
		fd = ::socket(AF_INET6, SOCK_STREAM, 0);
		if (fd < 0) {
			return -1;
		}
		int flags = ::fcntl(fd, F_GETFL, 0);
		::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		int rc = ::connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
		if (rc < 0 && errno != EINPROGRESS) {
			::close(fd);
			return -1;
		}
	} else {
		struct sockaddr_in sa = {};
		sa.sin_family = AF_INET;
		sa.sin_port = htons(ep.port);
		if (::inet_pton(AF_INET, ep.addr_str.c_str(), &sa.sin_addr) != 1) {
			return -1;
		}
		fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			return -1;
		}
		int flags = ::fcntl(fd, F_GETFL, 0);
		::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		int rc = ::connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
		if (rc < 0 && errno != EINPROGRESS) {
			::close(fd);
			return -1;
		}
	}

	struct pollfd pfd = {};
	pfd.fd = fd;
	pfd.events = POLLOUT;
	int prc = ::poll(&pfd, 1, timeout_ms);
	if (prc <= 0) {
		::close(fd);
		return -1;
	}
	int so_err = 0;
	socklen_t slen = sizeof(so_err);
	if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
		::close(fd);
		return -1;
	}

	// Restore blocking mode + TCP_NODELAY + SO_NOSIGPIPE
	int flags = ::fcntl(fd, F_GETFL, 0);
	::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
	int one = 1;
	::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
	::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	return fd;
}

static int
discover_and_connect_frames_tcp(DiscoveredEndpoint &out_ep)
{
	uint16_t port = 50052;
	if (const char *p_env = ::getenv("AURA_GRPC_PORT")) {
		int p = std::atoi(p_env);
		if (p > 0 && p < 65536) {
			port = static_cast<uint16_t>(p);
		}
	}

	// 1. Explicit host override (`fe80::...%en21` or `127.0.0.1`)
	if (const char *h_env = ::getenv("AURA_GRPC_HOST")) {
		if (h_env[0] != '\0') {
			std::string h(h_env);
			DiscoveredEndpoint ep;
			ep.port = port;
			auto pct = h.find('%');
			if (pct != std::string::npos) {
				ep.addr_str = h.substr(0, pct);
				ep.iface = h.substr(pct + 1);
				ep.scope_id = ::if_nametoindex(ep.iface.c_str());
				ep.is_ipv6 = true;
			} else if (h.find(':') != std::string::npos) {
				ep.addr_str = h;
				ep.is_ipv6 = true;
			} else {
				ep.addr_str = h;
				ep.is_ipv6 = false;
			}
			int fd = connect_tcp_endpoint(ep, 1500);
			if (fd >= 0) {
				out_ep = ep;
				return fd;
			}
		}
	}

	// 2. Gather local link-local IPv6 interfaces via getifaddrs() + IOKit XREAL NCM hint
	std::map<std::string, std::set<std::string>> iface_v6;
	std::map<std::string, std::vector<uint8_t>> iface_mac;
	struct ifaddrs *ifap = nullptr;
	if (::getifaddrs(&ifap) == 0 && ifap) {
		for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
			if (!ifa->ifa_name || !ifa->ifa_addr) {
				continue;
			}
			if ((ifa->ifa_flags & IFF_UP) == 0) {
				continue;
			}
			std::string ifn(ifa->ifa_name);
#ifdef __APPLE__
			if (ifa->ifa_addr->sa_family == AF_LINK) {
				const auto *sdl = reinterpret_cast<const struct sockaddr_dl *>(ifa->ifa_addr);
				if (sdl->sdl_alen == 6) {
					const uint8_t *m = reinterpret_cast<const uint8_t *>(LLADDR(sdl));
					if (m[0] != 0 || m[1] != 0 || m[2] != 0) {
						iface_mac[ifn].assign(m, m + 6);
					}
				}
			}
#endif
			if (ifa->ifa_addr->sa_family == AF_INET6) {
				const auto *s6 = reinterpret_cast<const struct sockaddr_in6 *>(ifa->ifa_addr);
				if (IN6_IS_ADDR_LINKLOCAL(&s6->sin6_addr)) {
					struct in6_addr clean = s6->sin6_addr;
					clean.s6_addr[2] = 0;
					clean.s6_addr[3] = 0;
					char str[INET6_ADDRSTRLEN] = {};
					if (::inet_ntop(AF_INET6, &clean, str, sizeof(str))) {
						iface_v6[ifn].insert(str);
					}
				}
			}
		}
		::freeifaddrs(ifap);
	}

	std::vector<std::string> candidates;
	std::vector<std::string> iokit_macs;
	if (const char *if_env = ::getenv("AURA_GRPC_IFACE")) {
		if (if_env[0] != '\0') {
			candidates.emplace_back(if_env);
		}
	}
#if defined(XRT_OS_OSX)
	find_xreal_iokit_ncm(candidates, iokit_macs);
#elif defined(XRT_OS_LINUX)
	// TODO(linux): Discover cdc_ncm USB 3318:043a netdev under /sys/class/net/*/device and NDP peers via netlink.
	if (candidates.empty()) {
		assert(!"XREAL Aura CDC-NCM auto-discovery not implemented on Linux (set AURA_GRPC_HOST or implement sysfs/netlink discovery)");
	}
#elif defined(XRT_OS_WINDOWS)
	// TODO(windows): Discover UsbNcm 3318:043a adapter via GetAdaptersAddresses and NDP peers via GetIpNetTable2.
	if (candidates.empty()) {
		assert(!"XREAL Aura CDC-NCM auto-discovery not implemented on Windows (set AURA_GRPC_HOST or implement IpHelper discovery)");
	}
#else
#error "XREAL Aura driver: unsupported target OS for CDC-NCM gRPC discovery"
#endif
	for (const auto &kv : iface_mac) {
		if (kv.second.size() == 6 && kv.second[0] == 0xfc && kv.second[1] == 0xd2 && kv.second[2] == 0xb6) {
			if (std::find(candidates.begin(), candidates.end(), kv.first) == candidates.end()) {
				candidates.push_back(kv.first);
			}
		}
	}
	for (const auto &kv : iface_v6) {
		if (kv.first.rfind("en", 0) == 0 && kv.first != "en0") {
			if (std::find(candidates.begin(), candidates.end(), kv.first) == candidates.end()) {
				candidates.push_back(kv.first);
			}
		}
	}

	for (const std::string &ifn : candidates) {
		uint32_t scope_id = ::if_nametoindex(ifn.c_str());
		if (scope_id == 0) {
			continue;
		}
		const auto &locals = iface_v6[ifn];
		std::vector<std::string> peers;

#ifdef __APPLE__
		trigger_ipv6_multicast_probe(scope_id);
		::usleep(40000);
		collect_ndp_neighbors(scope_id, locals, peers);
#endif
		// Add deterministic XREAL CDC-NCM peer EUI-64 candidates derived from host USB MAC (`fc:d2:b6:XX:YY:ZZ`)
		auto add_mac_candidates = [&](const uint8_t hm[6]) {
			const int deltas[] = {-3, -2, -1, 1, 2, 3, -4, 4};
			for (int d : deltas) {
				int last = static_cast<int>(hm[5]) + d;
				if (last >= 0 && last <= 255) {
					uint8_t pm[6] = {hm[0], hm[1], hm[2], hm[3], hm[4], static_cast<uint8_t>(last)};
					std::string cand = eui64_from_mac_bytes(pm);
					if (locals.count(cand) == 0 &&
					    std::find(peers.begin(), peers.end(), cand) == peers.end()) {
						peers.push_back(cand);
					}
				}
			}
			for (uint8_t x = 1; x <= 7; ++x) {
				uint8_t pm[6] = {hm[0], hm[1], hm[2], hm[3], hm[4], static_cast<uint8_t>(hm[5] ^ x)};
				std::string cand = eui64_from_mac_bytes(pm);
				if (locals.count(cand) == 0 &&
				    std::find(peers.begin(), peers.end(), cand) == peers.end()) {
					peers.push_back(cand);
				}
			}
		};

		if (iface_mac.count(ifn) && iface_mac[ifn].size() == 6) {
			add_mac_candidates(iface_mac[ifn].data());
		}
		for (const std::string &mh : iokit_macs) {
			if (mh.size() == 12) {
				uint8_t hm[6] = {};
				for (int i = 0; i < 6; ++i) {
					hm[i] = static_cast<uint8_t>(std::strtoul(mh.substr(i * 2, 2).c_str(), nullptr, 16));
				}
				add_mac_candidates(hm);
			}
		}

		for (const std::string &peer : peers) {
			DiscoveredEndpoint ep;
			ep.addr_str = peer;
			ep.iface = ifn;
			ep.scope_id = scope_id;
			ep.port = port;
			ep.is_ipv6 = true;
			int fd = connect_tcp_endpoint(ep, 450);
			if (fd >= 0) {
				out_ep = ep;
				return fd;
			}
		}
	}

	return -1;
}

} // namespace

// ---------------------------------------------------------------------------
// Active gRPC Client Implementation & Emergency Exit/Signal Blanking
// ---------------------------------------------------------------------------

struct aura_grpc_client
{
	struct aura_shared_state *st = nullptr;
	std::thread worker;
	std::atomic<bool> stop_flag{false};
	std::atomic<bool> notify_flag{false};

	std::mutex io_mu;
	int sock_fd = -1;
	SSL_CTX *ssl_ctx = nullptr;
	SSL *ssl = nullptr;
	bool h2_ready = false;
	uint32_t peer_max_frame = 16384;
	int64_t next_req_id = 1;

	int applied_power_mode = -1; // -1=unknown, 0=DISPLAY_ENABLED, 1=DISPLAY_DISABLED
	int applied_brightness = -1;
	int applied_dimming = -1;
	int applied_lsr_location = -1; // -1=unknown, 1=LSR_LOCATION_HOST, 2=LSR_LOCATION_FRAMES
	bool seen_initial_lsr_state = false;
	bool triggered_rebounce = false;
	std::atomic<bool> reconnect_flag{false};
	int64_t pending_ptp_t1_epoch_ns = 0;

	// Gathered fallback IMU samples over gRPC (used only if 2 kHz USB IMU is inactive)
	bool have_grpc_accel = false;
	struct xrt_vec3 latest_grpc_accel = {0.0f, 9.81f, 0.0f};
};

namespace {

static std::mutex g_emergency_mu;
static aura_grpc_client *g_active_client = nullptr;
static bool g_hooks_installed = false;
static struct sigaction g_prev_sigint = {};
static struct sigaction g_prev_sigterm = {};

static bool
ssl_write_all_locked(SSL *ssl, const uint8_t *data, size_t len)
{
	if (!ssl) {
		return false;
	}
	size_t off = 0;
	while (off < len) {
		int w = SSL_write(ssl, data + off, static_cast<int>(len - off));
		if (w <= 0) {
			int err = SSL_get_error(ssl, w);
			if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
				::usleep(1000);
				continue;
			}
			return false;
		}
		off += static_cast<size_t>(w);
	}
	return true;
}

static bool
h2_send_frame_locked(SSL *ssl, uint8_t ftype, uint8_t flags, uint32_t stream_id, const uint8_t *payload, size_t len)
{
	uint8_t hdr[9];
	hdr[0] = static_cast<uint8_t>((len >> 16) & 0xFF);
	hdr[1] = static_cast<uint8_t>((len >> 8) & 0xFF);
	hdr[2] = static_cast<uint8_t>(len & 0xFF);
	hdr[3] = ftype;
	hdr[4] = flags;
	uint32_t sid = stream_id & 0x7FFFFFFFu;
	hdr[5] = static_cast<uint8_t>((sid >> 24) & 0xFF);
	hdr[6] = static_cast<uint8_t>((sid >> 16) & 0xFF);
	hdr[7] = static_cast<uint8_t>((sid >> 8) & 0xFF);
	hdr[8] = static_cast<uint8_t>(sid & 0xFF);

	if (!ssl_write_all_locked(ssl, hdr, sizeof(hdr))) {
		return false;
	}
	if (len > 0 && payload != nullptr) {
		return ssl_write_all_locked(ssl, payload, len);
	}
	return true;
}

static int64_t
grpc_send_request_locked(aura_grpc_client *c, const std::vector<uint8_t> &req_body_without_id)
{
	if (!c->ssl || !c->h2_ready) {
		return -1;
	}
	int64_t rid = c->next_req_id++;
	std::vector<uint8_t> pb;
	pb.reserve(12 + req_body_without_id.size());
	pb_put_uint(pb, 1, static_cast<uint64_t>(rid)); // field 1: request_id
	pb.insert(pb.end(), req_body_without_id.begin(), req_body_without_id.end());

	std::vector<uint8_t> framed(5 + pb.size());
	framed[0] = 0; // uncompressed
	uint32_t mlen = static_cast<uint32_t>(pb.size());
	framed[1] = static_cast<uint8_t>((mlen >> 24) & 0xFF);
	framed[2] = static_cast<uint8_t>((mlen >> 16) & 0xFF);
	framed[3] = static_cast<uint8_t>((mlen >> 8) & 0xFF);
	framed[4] = static_cast<uint8_t>(mlen & 0xFF);
	std::memcpy(framed.data() + 5, pb.data(), pb.size());

	size_t chunk_max = std::min<size_t>(c->peer_max_frame, 32768);
	for (size_t off = 0; off < framed.size(); off += chunk_max) {
		size_t n = std::min(chunk_max, framed.size() - off);
		if (!h2_send_frame_locked(c->ssl, H2_DATA, 0, 1, framed.data() + off, n)) {
			return -1;
		}
	}
	return rid;
}

static int64_t
realtime_epoch_ns()
{
	struct timespec ts = {};
	::clock_gettime(CLOCK_REALTIME, &ts);
	return static_cast<int64_t>(ts.tv_sec) * INT64_C(1000000000) + static_cast<int64_t>(ts.tv_nsec);
}

static int64_t
send_ptp_sync_request_locked(aura_grpc_client *c)
{
	// RequestToFrames field 10: ptp_request { 1: SyncRequest {} }
	std::vector<uint8_t> empty_sync;
	std::vector<uint8_t> ptp_msg;
	pb_put_msg(ptp_msg, 1, empty_sync);
	std::vector<uint8_t> req;
	pb_put_msg(req, 10, ptp_msg);
	c->pending_ptp_t1_epoch_ns = realtime_epoch_ns();
	return grpc_send_request_locked(c, req);
}

static int64_t
send_power_mode_locked(aura_grpc_client *c, int power_mode)
{
	// RequestToFrames field 27: display_set_power_mode_request { 1: power_mode (0=ENABLED, 1=DISABLED) }
	std::vector<uint8_t> sub;
	if (power_mode != 0) {
		pb_put_uint(sub, 1, static_cast<uint64_t>(power_mode));
	}
	std::vector<uint8_t> req;
	pb_put_msg(req, 27, sub);
	int64_t rid = grpc_send_request_locked(c, req);
	if (rid > 0) {
		c->applied_power_mode = power_mode;
	}
	return rid;
}

static int64_t
send_lsr_transport_locked(aura_grpc_client *c, int location)
{
	// RequestToFrames field 38: set_lsr_transport_request { 1: transport { 1: location, 2: type, 3: format } }
	std::vector<uint8_t> lsr_tr;
	if (location == 2 /* LSR_LOCATION_FRAMES */) {
		pb_put_uint(lsr_tr, 1, 2); // LSR_LOCATION_FRAMES = 2 (GDC mesh_mode = 0 on-chip ATW+GDC)
		pb_put_uint(lsr_tr, 2, 1); // LSR_TRANSPORT_PIXELS = 1
		pb_put_uint(lsr_tr, 3, 1); // LSR_FORMAT_FULL_RAW = 1
	} else {
		pb_put_uint(lsr_tr, 1, 1); // LSR_LOCATION_HOST = 1 (ignores row y=0 pixel metadata)
	}
	std::vector<uint8_t> lsr_sub;
	pb_put_msg(lsr_sub, 1, lsr_tr);
	std::vector<uint8_t> req_lsr;
	pb_put_msg(req_lsr, 38, lsr_sub);
	int64_t rid = grpc_send_request_locked(c, req_lsr);
	if (rid > 0) {
		c->applied_lsr_location = location;
	}
	return rid;
}

static void
emergency_blank_active_oleds()
{
	std::lock_guard<std::mutex> lk(g_emergency_mu);
	if (!g_active_client) {
		return;
	}
	g_active_client->stop_flag.store(true);
	std::lock_guard<std::mutex> iolk(g_active_client->io_mu);
	if (g_active_client->ssl && g_active_client->h2_ready) {
		(void)send_lsr_transport_locked(g_active_client, 1 /* LSR_LOCATION_HOST */);
		(void)send_power_mode_locked(g_active_client, 1 /* DISPLAY_DISABLED */);
		::usleep(30000);
		(void)h2_send_frame_locked(g_active_client->ssl, H2_DATA, H2_FLAG_END_STREAM, 1, nullptr, 0);
	}
}

static void
emergency_signal_handler(int sig)
{
	// Stop worker from re-enabling LSR_LOCATION_FRAMES during signal teardown, then park + blank.
	if (g_active_client) {
		g_active_client->stop_flag.store(true);
		if (g_active_client->ssl && g_active_client->h2_ready && g_active_client->io_mu.try_lock()) {
			(void)send_lsr_transport_locked(g_active_client, 1 /* LSR_LOCATION_HOST */);
			(void)send_power_mode_locked(g_active_client, 1 /* DISPLAY_DISABLED */);
			g_active_client->io_mu.unlock();
		}
	}
	struct sigaction *prev = (sig == SIGINT) ? &g_prev_sigint : &g_prev_sigterm;
	if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN && prev->sa_handler != nullptr) {
		prev->sa_handler(sig);
	} else {
		::signal(sig, SIG_DFL);
		::raise(sig);
	}
}

static void
install_emergency_blank_hooks_once()
{
	std::lock_guard<std::mutex> lk(g_emergency_mu);
	if (g_hooks_installed) {
		return;
	}
	g_hooks_installed = true;
	std::atexit(emergency_blank_active_oleds);

	struct sigaction sa = {};
	sa.sa_handler = emergency_signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	::sigaction(SIGINT, &sa, &g_prev_sigint);
	::sigaction(SIGTERM, &sa, &g_prev_sigterm);
}

// ---------------------------------------------------------------------------
// Response Parsers (`ObserveState`, `Input.OpenStream`, `ReceiveBlob`, `Sensor`)
// ---------------------------------------------------------------------------

static void
handle_key_event(struct aura_shared_state *st, int32_t action, int32_t key_code)
{
	if (action != 1 && action != 2) {
		return;
	}
	bool pressed = (action == 1); // 1 = ACTION_DOWN, 2 = ACTION_UP

	// Map Linux EV_KEY codes (and raw X1 Dove key indices) to the 4 physical temple buttons.
	enum aura_button_id btn;
	switch (key_code) {
	case 102: // KEY_HOME
	case 172: // KEY_HOMEPAGE
	case 116: // KEY_POWER
	case 139: // KEY_MENU
	case 28:  // KEY_ENTER
	case 125: // KEY_LEFTMETA
	case 1:   // Raw key 1
		btn = AURA_BTN_HOME;
		break;

	case 115: // KEY_VOLUMEUP
	case 2:   // Raw key 2
		btn = AURA_BTN_VOL_UP;
		break;

	case 114: // KEY_VOLUMEDOWN
	case 3:   // Raw key 3
		btn = AURA_BTN_VOL_DOWN;
		break;

	case 224: // KEY_BRIGHTNESSDOWN
	case 225: // KEY_BRIGHTNESSUP
	case 243: // KEY_BRIGHTNESS_CYCLE
	case 244: // KEY_BRIGHTNESS_AUTO
	case 431: // KEY_DISPLAYTOGGLE
	case 373: // KEY_MODE
	case 148: // KEY_PROG1
	case 149: // KEY_PROG2
	case 4:   // Raw key 4
		btn = AURA_BTN_BRIGHTNESS;
		break;

	default:
		U_LOG_IFL_I(st->log_level, "XREAL Aura gRPC KeyEvent: unmapped key_code=%d action=%s (mapping to Brightness)",
		            key_code, pressed ? "DOWN" : "UP");
		btn = AURA_BTN_BRIGHTNESS;
		break;
	}

	aura_shared_set_button(st, btn, pressed, "gRPC");
}

static void
parse_observe_state_response(aura_grpc_client *c, const uint8_t *buf, size_t len)
{
	struct aura_shared_state *st = c->st;
	uint32_t state_key = 0;
	const uint8_t *val_p = nullptr;
	size_t val_len = 0;

	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 1 && wt == 0) {
			uint64_t v = 0;
			if (!r.read_varint(v)) {
				break;
			}
			state_key = static_cast<uint32_t>(v);
		} else if (fno == 2 && wt == 2) {
			if (!r.read_len(val_p, val_len)) {
				break;
			}
		} else if (!r.skip(wt)) {
			break;
		}
	}

	if (!val_p) {
		return;
	}

	PbReader vr{val_p, val_p + val_len};
	while (!vr.eof()) {
		uint64_t tag = 0;
		if (!vr.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		const uint8_t *sp = nullptr;
		size_t sl = 0;

		if (fno == 7 && wt == 2) {
			// DeviceWearStateValue { 1: bool is_worn } — proto3 omits field 1 when false!
			if (!vr.read_len(sp, sl)) {
				break;
			}
			bool is_worn = false;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 1 && (st_tag & 7) == 0) {
					uint64_t b = 0;
					if (sr.read_varint(b)) {
						is_worn = (b != 0);
					}
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}
			aura_shared_set_wear_state(st, is_worn, "ObserveState");
		} else if (fno == 3 && wt == 2) {
			// ProductInfoValue { 2: serial_number }
			if (!vr.read_len(sp, sl)) {
				break;
			}
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 2 && (st_tag & 7) == 2) {
					const uint8_t *s_ptr = nullptr;
					size_t s_len = 0;
					if (sr.read_len(s_ptr, s_len) && s_len > 0) {
						os_mutex_lock(&st->mutex);
						size_t n = std::min(s_len, sizeof(st->serial_number) - 1);
						std::memcpy(st->serial_number, s_ptr, n);
						st->serial_number[n] = '\0';
						os_mutex_unlock(&st->mutex);
					}
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}
		} else if (fno == 8 && wt == 2) {
			// SoftwareInfoValue { 1: os_build_id }
			if (!vr.read_len(sp, sl)) {
				break;
			}
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 1 && (st_tag & 7) == 2) {
					const uint8_t *s_ptr = nullptr;
					size_t s_len = 0;
					if (sr.read_len(s_ptr, s_len) && s_len > 0) {
						os_mutex_lock(&st->mutex);
						size_t n = std::min(s_len, sizeof(st->firmware_version) - 1);
						std::memcpy(st->firmware_version, s_ptr, n);
						st->firmware_version[n] = '\0';
						os_mutex_unlock(&st->mutex);
					}
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}
		} else if (fno == 4 && wt == 2) {
			// DisplayBrightnessValue { 1: uint32 value }
			if (!vr.read_len(sp, sl)) {
				break;
			}
			uint64_t val = 0;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 1 && (st_tag & 7) == 0) {
					sr.read_varint(val);
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}
			os_mutex_lock(&st->mutex);
			st->observed_brightness_raw = static_cast<int>(val);
			os_mutex_unlock(&st->mutex);
		} else if (fno == 10 && wt == 2) {
			// DisplayDimmingValue { 1: uint32 level }
			if (!vr.read_len(sp, sl)) {
				break;
			}
			uint64_t lvl = 0;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 1 && (st_tag & 7) == 0) {
					sr.read_varint(lvl);
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}
			os_mutex_lock(&st->mutex);
			st->observed_dimming_level = static_cast<int>(lvl);
			os_mutex_unlock(&st->mutex);
		} else if (fno == 14 && wt == 2) {
			// LsrTransportValue { 1: LsrTransport { 1: location (1=HOST, 2=FRAMES) } }
			if (!vr.read_len(sp, sl)) {
				break;
			}
			uint64_t loc = 0;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t st_tag = 0;
				if (!sr.read_varint(st_tag)) {
					break;
				}
				if ((st_tag >> 3) == 1 && (st_tag & 7) == 2) {
					const uint8_t *tp = nullptr;
					size_t tl = 0;
					if (sr.read_len(tp, tl)) {
						PbReader tr{tp, tp + tl};
						while (!tr.eof()) {
							uint64_t t_tag = 0;
							if (!tr.read_varint(t_tag)) {
								break;
							}
							if ((t_tag >> 3) == 1 && (t_tag & 7) == 0) {
								tr.read_varint(loc);
							} else if (!tr.skip(static_cast<uint32_t>(t_tag & 7))) {
								break;
							}
						}
					}
				} else if (!sr.skip(static_cast<uint32_t>(st_tag & 7))) {
					break;
				}
			}

			if (!c->seen_initial_lsr_state) {
				c->seen_initial_lsr_state = true;
				bool need_rebounce = false;
				os_mutex_lock(&st->mutex);
				st->initial_lsr_checked = true;
				if (st->hw_lsr_enabled && loc == 2 && !st->boot_was_shielded && !c->triggered_rebounce) {
					st->request_shielded_rebounce = true;
					st->rebounce_in_progress = true;
					st->grpc_connected = false;
					need_rebounce = true;
				}
				os_mutex_unlock(&st->mutex);

				if (need_rebounce) {
					c->triggered_rebounce = true;
					c->reconnect_flag.store(true);
					U_LOG_IFL_I(st->log_level,
					            "XREAL Aura: glasses booted with LSR_LOCATION_FRAMES on unshielded "
					            "macOS desktop — scheduling shielded Halo reset for clean NRPerception");
				} else {
					c->notify_flag.store(true);
				}
			}
		} else if (!vr.skip(wt)) {
			break;
		}
	}
	(void)state_key;
}

static void
parse_input_stream_response(struct aura_shared_state *st, const uint8_t *buf, size_t len)
{
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 1 && wt == 2) {
			const uint8_t *kp = nullptr;
			size_t kl = 0;
			if (!r.read_len(kp, kl)) {
				break;
			}
			int32_t action = 0;
			int32_t key_code = 0;
			PbReader kr{kp, kp + kl};
			while (!kr.eof()) {
				uint64_t ktag = 0;
				if (!kr.read_varint(ktag)) {
					break;
				}
				uint32_t kfno = static_cast<uint32_t>(ktag >> 3);
				uint32_t kwt = static_cast<uint32_t>(ktag & 7);
				uint64_t v = 0;
				if (kfno == 1 && kwt == 0 && kr.read_varint(v)) {
					action = static_cast<int32_t>(v);
				} else if (kfno == 2 && kwt == 0 && kr.read_varint(v)) {
					key_code = static_cast<int32_t>(v);
				} else if (!kr.skip(kwt)) {
					break;
				}
			}
			handle_key_event(st, action, key_code);
		} else if (!r.skip(wt)) {
			break;
		}
	}
}

static void
parse_sensor_stream_response(aura_grpc_client *c, const uint8_t *buf, size_t len)
{
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 1 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			int32_t sensor_id = 0;
			uint64_t ts_ns = 0;
			float vals[8] = {};
			size_t val_count = 0;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t stag = 0;
				if (!sr.read_varint(stag)) {
					break;
				}
				uint32_t sfno = static_cast<uint32_t>(stag >> 3);
				uint32_t swt = static_cast<uint32_t>(stag & 7);
				uint64_t v = 0;
				if (sfno == 1 && swt == 0 && sr.read_varint(v)) {
					sensor_id = static_cast<int32_t>(v);
				} else if (sfno == 2 && swt == 0 && sr.read_varint(v)) {
					ts_ns = v;
				} else if (sfno == 4 && swt == 2) {
					// Packed repeated float
					const uint8_t *fp = nullptr;
					size_t fl = 0;
					if (!sr.read_len(fp, fl)) {
						break;
					}
					for (size_t off = 0; off + 4 <= fl && val_count < 8; off += 4) {
						std::memcpy(&vals[val_count++], fp + off, 4);
					}
				} else if (sfno == 4 && swt == 5) {
					uint32_t bits = 0;
					if (!sr.read_fixed32(bits)) {
						break;
					}
					if (val_count < 8) {
						std::memcpy(&vals[val_count++], &bits, 4);
					}
				} else if (!sr.skip(swt)) {
					break;
				}
			}

			if (sensor_id == 1 && val_count >= 3) {
				c->latest_grpc_accel = {vals[0], vals[1], vals[2]};
				c->have_grpc_accel = true;
			} else if (sensor_id == 2 && val_count >= 3) {
				// Fallback to gRPC 500 Hz IMU only when 2 kHz USB IMU has not delivered samples.
				bool usb_active = false;
				os_mutex_lock(&c->st->mutex);
				usb_active = (c->st->usb_imu_samples > 0);
				os_mutex_unlock(&c->st->mutex);
				if (!usb_active && c->have_grpc_accel) {
					struct xrt_vec3 gyro = {vals[0], vals[1], vals[2]};
					aura_shared_push_imu_sample(c->st, 0, ts_ns, &gyro, &c->latest_grpc_accel, 36.0f,
					                            false /* from_usb */);
				}
			}
		} else if (!r.skip(wt)) {
			break;
		}
	}
}

static void
parse_blob_response(struct aura_shared_state *st, int eye_idx, const uint8_t *buf, size_t len)
{
	if (eye_idx < 0 || eye_idx > 1) {
		return;
	}
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 2 && wt == 2) {
			const uint8_t *payload = nullptr;
			size_t plen = 0;
			if (r.read_len(payload, plen) && plen == AURA_CBC_BYTES_PER_EYE) {
				os_mutex_lock(&st->mutex);
				std::memcpy(st->mesh_cbc[eye_idx], payload, AURA_CBC_BYTES_PER_EYE);
				st->mesh_generation++;
				os_mutex_unlock(&st->mutex);
				U_LOG_IFL_I(st->log_level,
				            "XREAL Aura: loaded live factory FORMAT_V1_CBC %s distortion mesh (%zu B)",
				            eye_idx == 0 ? "LEFT" : "RIGHT", plen);
			}
		} else if (!r.skip(wt)) {
			break;
		}
	}
}

static void
parse_ptp_response(aura_grpc_client *c, const uint8_t *buf, size_t len)
{
	int64_t t4 = realtime_epoch_ns();
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 2 && wt == 2) {
			// PrecisionTimeProtocolMessage.sync_response { 1: t2_time_since_epoch_ns, 2: t3_time_since_epoch_ns }
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			uint64_t t2 = 0;
			uint64_t t3 = 0;
			PbReader sr{sp, sp + sl};
			while (!sr.eof()) {
				uint64_t stag = 0;
				if (!sr.read_varint(stag)) {
					break;
				}
				uint32_t sfno = static_cast<uint32_t>(stag >> 3);
				uint32_t swt = static_cast<uint32_t>(stag & 7);
				if (sfno == 1 && swt == 0) {
					sr.read_varint(t2);
				} else if (sfno == 2 && swt == 0) {
					sr.read_varint(t3);
				} else if (!sr.skip(swt)) {
					break;
				}
			}
			std::lock_guard<std::mutex> iolk(c->io_mu);
			if (c->ssl && c->h2_ready && c->pending_ptp_t1_epoch_ns > 0 && t2 > 0 && t3 > 0) {
				std::vector<uint8_t> dreq;
				pb_put_uint(dreq, 1, static_cast<uint64_t>(c->pending_ptp_t1_epoch_ns));
				pb_put_uint(dreq, 2, t2);
				pb_put_uint(dreq, 3, t3);
				pb_put_uint(dreq, 4, static_cast<uint64_t>(t4));
				std::vector<uint8_t> ptp_msg;
				pb_put_msg(ptp_msg, 3, dreq); // field 3: DelayRequest
				std::vector<uint8_t> req;
				pb_put_msg(req, 10, ptp_msg); // field 10: ptp_request
				(void)grpc_send_request_locked(c, req);
			}
		} else if (!r.skip(wt)) {
			break;
		}
	}
}

static void
parse_watch_logs_response(aura_grpc_client *c, const uint8_t *buf, size_t len)
{
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 1 && wt == 2) {
			const uint8_t *ep = nullptr;
			size_t el = 0;
			if (!r.read_len(ep, el)) {
				break;
			}
			std::string ltag;
			std::string lmsg;
			PbReader er{ep, ep + el};
			while (!er.eof()) {
				uint64_t etag = 0;
				if (!er.read_varint(etag)) {
					break;
				}
				uint32_t efno = static_cast<uint32_t>(etag >> 3);
				uint32_t ewt = static_cast<uint32_t>(etag & 7);
				const uint8_t *sp = nullptr;
				size_t sl = 0;
				if (efno == 1 && ewt == 2 && er.read_len(sp, sl)) {
					ltag.assign(reinterpret_cast<const char *>(sp), sl);
				} else if (efno == 4 && ewt == 2 && er.read_len(sp, sl)) {
					lmsg.assign(reinterpret_cast<const char *>(sp), sl);
				} else if (!er.skip(ewt)) {
					break;
				}
			}
			if (!lmsg.empty()) {
				// Auto-detect NaN-poisoned NRPerception state (caused whenever X1 scanned an unshielded
				// white macOS Menu Bar at row y=0 prior to OpenXR launch) and trigger a one-time
				// shielded Halo reset while AuraShieldWindow covers (0,0..3840,1200) in black!
				if (c->st->hw_lsr_enabled && !c->triggered_rebounce &&
				    (lmsg.find("tracking pose invalid") != std::string::npos ||
				     lmsg.find("pred vector invalid") != std::string::npos)) {
					bool schedule = false;
					os_mutex_lock(&c->st->mutex);
					if (!c->st->request_shielded_rebounce && !c->st->rebounce_in_progress) {
						c->st->request_shielded_rebounce = true;
						c->st->rebounce_in_progress = true;
						c->st->grpc_connected = false;
						schedule = true;
					}
					os_mutex_unlock(&c->st->mutex);
					c->triggered_rebounce = true;
					c->reconnect_flag.store(true);
					if (schedule) {
						U_LOG_IFL_I(c->st->log_level,
						            "XREAL Aura: detected NaN-poisoned NRPerception state from prior "
						            "desktop session — performing shielded Halo reset...");
					}
				}

				if (c->st->watch_x1_logs &&
				    (ltag == "Flinger" || lmsg.find("Flinger") != std::string::npos ||
				     lmsg.find("pixel_data") != std::string::npos ||
				     lmsg.find("LsrTransport") != std::string::npos ||
				     lmsg.find("pose_error") != std::string::npos ||
				     lmsg.find("input_latency") != std::string::npos ||
				     lmsg.find("Remote Reset") != std::string::npos ||
				     lmsg.find("oled resolution") != std::string::npos)) {
					U_LOG_IFL_I(c->st->log_level, "X1 [%s] %s", ltag.c_str(), lmsg.c_str());
				}
			}
		} else if (!r.skip(wt)) {
			break;
		}
	}
}

static void
parse_response_from_frames(aura_grpc_client *c,
                           const uint8_t *buf,
                           size_t len,
                           int64_t left_blob_rid,
                           int64_t right_blob_rid)
{
	int64_t req_id = 0;
	uint32_t status = 0;
	PbReader r{buf, buf + len};
	while (!r.eof()) {
		uint64_t tag = 0;
		if (!r.read_varint(tag)) {
			break;
		}
		uint32_t fno = static_cast<uint32_t>(tag >> 3);
		uint32_t wt = static_cast<uint32_t>(tag & 7);
		if (fno == 1 && wt == 0) {
			uint64_t v = 0;
			if (!r.read_varint(v)) {
				break;
			}
			req_id = static_cast<int64_t>(v);
		} else if (fno == 2 && wt == 0) {
			uint64_t v = 0;
			if (!r.read_varint(v)) {
				break;
			}
			status = static_cast<uint32_t>(v);
		} else if (fno == 8 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			parse_observe_state_response(c, sp, sl);
		} else if (fno == 12 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			parse_ptp_response(c, sp, sl);
		} else if (fno == 14 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			parse_watch_logs_response(c, sp, sl);
		} else if (fno == 17 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			parse_sensor_stream_response(c, sp, sl);
		} else if (fno == 18 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			int eye = (req_id == left_blob_rid) ? 0 : (req_id == right_blob_rid ? 1 : -1);
			parse_blob_response(c->st, eye, sp, sl);
		} else if (fno == 21 && wt == 2) {
			const uint8_t *sp = nullptr;
			size_t sl = 0;
			if (!r.read_len(sp, sl)) {
				break;
			}
			parse_input_stream_response(c->st, sp, sl);
		} else if (!r.skip(wt)) {
			break;
		}
	}
	(void)status;
}

static void
sync_desired_display_controls(aura_grpc_client *c)
{
	if (c->stop_flag.load()) {
		return;
	}
	uint64_t now_ns = os_monotonic_get_ns();
	bool want_oled_on = false;
	int want_brightness = 70;
	int want_dimming = 4;
	int target_lsr_loc = 1; // LSR_LOCATION_HOST until time-sync & LSR swapchain row are ready

	os_mutex_lock(&c->st->mutex);
	want_oled_on = aura_shared_should_enable_oled_locked(c->st, now_ns);
	if (c->st->hw_lsr_enabled && c->st->lsr_valid_frames_encoded < 2) {
		// Keep X1 in DISPLAY_DISABLED (`no_present = 1`) during Vulkan/swapchain startup until
		// at least 2 valid 1280x1 RemoteLsrPoseData frames have been stamped!
		want_oled_on = false;
	}
	want_brightness = c->st->desired_brightness_pct;
	want_dimming = c->st->desired_dimming_level;
	if (c->st->hw_lsr_enabled && c->seen_initial_lsr_state && !c->st->request_shielded_rebounce &&
	    c->st->usb_timesync_converged && c->st->lsr_valid_frames_encoded >= 2) {
		target_lsr_loc = 2; // LSR_LOCATION_FRAMES
	}
	if (c->st->force_unblank_enabled && now_ns >= c->st->force_unblank_deadline_ns &&
	    !c->st->force_unblank_expired_logged) {
		c->st->force_unblank_expired_logged = true;
		U_LOG_IFL_W(c->st->log_level,
		            "XREAL Aura SAFETY: 60s AURA_FORCE_UNBLANK desk-test timer expired while unworn — "
		            "auto-blanking OLED panels to prevent burn-in!");
	}
	os_mutex_unlock(&c->st->mutex);

	int target_power_mode = want_oled_on ? 0 /* DISPLAY_ENABLED */ : 1 /* DISPLAY_DISABLED */;

	std::lock_guard<std::mutex> iolk(c->io_mu);
	if (!c->ssl || !c->h2_ready) {
		return;
	}

	if (c->applied_dimming != want_dimming) {
		std::vector<uint8_t> sub;
		if (want_dimming != 0) {
			pb_put_uint(sub, 1, static_cast<uint64_t>(want_dimming));
		}
		std::vector<uint8_t> req;
		pb_put_msg(req, 28, sub); // display_set_dimming_level_request
		if (grpc_send_request_locked(c, req) > 0) {
			c->applied_dimming = want_dimming;
		}
	}

	if (c->applied_brightness != want_brightness) {
		std::vector<uint8_t> sub;
		if (want_brightness != 0) {
			pb_put_uint(sub, 1, static_cast<uint64_t>(want_brightness));
		}
		std::vector<uint8_t> req;
		pb_put_msg(req, 8, sub); // display_set_brightness_request
		if (grpc_send_request_locked(c, req) > 0) {
			c->applied_brightness = want_brightness;
		}
	}

	if (c->applied_lsr_location != target_lsr_loc) {
		if (send_lsr_transport_locked(c, target_lsr_loc) > 0) {
			U_LOG_IFL_I(c->st->log_level, "XREAL Aura X1 LSR transport -> %s",
			            target_lsr_loc == 2 ? "LSR_LOCATION_FRAMES (1280x1 pixel pose + on-chip 600 Hz ATW/GDC)"
			                                : "LSR_LOCATION_HOST (row y=0 metadata parked)");
		}
	}

	if (c->applied_power_mode != target_power_mode) {
		if (send_power_mode_locked(c, target_power_mode) > 0) {
			os_mutex_lock(&c->st->mutex);
			c->st->display_power_enabled = (target_power_mode == 0);
			bool worn = c->st->is_worn;
			os_mutex_unlock(&c->st->mutex);
			U_LOG_IFL_I(c->st->log_level, "XREAL Aura OLED panels -> %s (is_worn=%d)",
			            target_power_mode == 0 ? "UNBLANKED (ENABLED)" : "BLANKED (DISABLED - burn-in guard)",
			            worn ? 1 : 0);
		}
	}
}

static void
close_connection_locked(aura_grpc_client *c)
{
	c->h2_ready = false;
	if (c->ssl) {
		SSL_shutdown(c->ssl);
		SSL_free(c->ssl);
		c->ssl = nullptr;
	}
	if (c->ssl_ctx) {
		SSL_CTX_free(c->ssl_ctx);
		c->ssl_ctx = nullptr;
	}
	if (c->sock_fd >= 0) {
		::close(c->sock_fd);
		c->sock_fd = -1;
	}
	c->applied_power_mode = -1;
	c->applied_brightness = -1;
	c->applied_dimming = -1;
	c->applied_lsr_location = -1;
	c->seen_initial_lsr_state = false;
	c->reconnect_flag.store(false);
	if (c->st != nullptr) {
		os_mutex_lock(&c->st->mutex);
		c->st->grpc_connected = false;
		os_mutex_unlock(&c->st->mutex);
	}
}

static void
run_grpc_worker(aura_grpc_client *c)
{
#ifdef __APPLE__
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
	while (!c->stop_flag.load()) {
		DiscoveredEndpoint ep;
		int fd = discover_and_connect_frames_tcp(ep);
		if (fd < 0) {
			for (int i = 0; i < 10 && !c->stop_flag.load(); ++i) {
				::usleep(50000);
			}
			continue;
		}
		{
			int one = 1;
			(void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			int rcvbuf = 1024 * 1024;
			(void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
		}

		SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
		if (!ctx) {
			::close(fd);
			continue;
		}
		SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
		SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);

		// Load embedded Leopard Root CA
		BIO *bio = BIO_new_mem_buf(kLeopardRootCaPem, -1);
		X509 *ca_cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
		if (bio) {
			BIO_free(bio);
		}
		if (!ca_cert) {
			SSL_CTX_free(ctx);
			::close(fd);
			continue;
		}
		X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), ca_cert);
		X509_free(ca_cert);

		// ALPN = ["h2"]
		const uint8_t alpn_h2[] = {2, 'h', '2'};
		SSL_CTX_set_alpn_protos(ctx, alpn_h2, sizeof(alpn_h2));

		SSL *ssl = SSL_new(ctx);
		SSL_set_fd(ssl, fd);
		SSL_set_tlsext_host_name(ssl, "localhost");
		X509_VERIFY_PARAM *vparam = SSL_get0_param(ssl);
		X509_VERIFY_PARAM_set1_host(vparam, "localhost", 0);

		if (SSL_connect(ssl) != 1) {
			U_LOG_IFL_W(c->st->log_level, "XREAL Aura: TLS 1.3 handshake to [%s%%%s]:%u failed",
			            ep.addr_str.c_str(), ep.iface.c_str(), ep.port);
			SSL_free(ssl);
			SSL_CTX_free(ctx);
			::close(fd);
			::usleep(300000);
			continue;
		}

		const uint8_t *alpn_sel = nullptr;
		unsigned int alpn_len = 0;
		SSL_get0_alpn_selected(ssl, &alpn_sel, &alpn_len);
		if (alpn_len != 2 || std::memcmp(alpn_sel, "h2", 2) != 0) {
			U_LOG_IFL_W(c->st->log_level, "XREAL Aura: server did not negotiate ALPN h2");
			SSL_free(ssl);
			SSL_CTX_free(ctx);
			::close(fd);
			continue;
		}

		int64_t left_blob_rid = -1;
		int64_t right_blob_rid = -1;

		{
			std::lock_guard<std::mutex> iolk(c->io_mu);
			c->sock_fd = fd;
			c->ssl_ctx = ctx;
			c->ssl = ssl;
			c->peer_max_frame = 16384;
			c->next_req_id = 1;

			// HTTP/2 Preface + SETTINGS (ENABLE_PUSH=0, INITIAL_WINDOW_SIZE=16MiB) + WINDOW_UPDATE + HEADERS
			const uint8_t settings_pl[12] = {
			    0x00, 0x02, 0x00, 0x00, 0x00, 0x00, // SETTINGS_ENABLE_PUSH = 0
			    0x00, 0x04, 0x01, 0x00, 0x00, 0x00, // SETTINGS_INITIAL_WINDOW_SIZE = 16 MiB
			};
			uint32_t win_delta = (16u * 1024u * 1024u) - 65535u;
			uint8_t wupd[4] = {
			    static_cast<uint8_t>((win_delta >> 24) & 0xFF),
			    static_cast<uint8_t>((win_delta >> 16) & 0xFF),
			    static_cast<uint8_t>((win_delta >> 8) & 0xFF),
			    static_cast<uint8_t>(win_delta & 0xFF),
			};
			auto hdr_block = hpack_encode_start_streaming_headers("localhost");

			bool ok = ssl_write_all_locked(ssl, kH2Preface, sizeof(kH2Preface)) &&
			          h2_send_frame_locked(ssl, H2_SETTINGS, 0, 0, settings_pl, sizeof(settings_pl)) &&
			          h2_send_frame_locked(ssl, H2_WINDOW_UPDATE, 0, 0, wupd, sizeof(wupd)) &&
			          h2_send_frame_locked(ssl, H2_HEADERS, H2_FLAG_END_HEADERS, 1, hdr_block.data(),
			                               hdr_block.size());
			if (!ok) {
				close_connection_locked(c);
				continue;
			}
			c->h2_ready = true;

			// 1. Activate protocol v1
			{
				std::vector<uint8_t> pvr_q; // command=0 (QUERY)
				std::vector<uint8_t> req_q;
				pb_put_msg(req_q, 2, pvr_q);
				grpc_send_request_locked(c, req_q);

				std::vector<uint8_t> pvr_a;
				pb_put_uint(pvr_a, 1, 1); // command = ACTIVATE (1)
				pb_put_uint(pvr_a, 2, 1); // desired_version = 1
				pb_put_str(pvr_a, 3, "monado-aura-macos/1.0");
				std::vector<uint8_t> req_a;
				pb_put_msg(req_a, 2, pvr_a);
				grpc_send_request_locked(c, req_a);
			}

			// 2. Burn-in guard: start with OLED panels DISABLED until wear state confirms worn!
			send_power_mode_locked(c, 1 /* DISPLAY_DISABLED */);

			// 3. Subscribe to ObserveState (field 6), Input.OpenStream (field 19), and optional X1 WatchLogs (field 12)
			{
				std::vector<uint8_t> empty_sub;
				std::vector<uint8_t> req_obs;
				pb_put_msg(req_obs, 6, empty_sub);
				grpc_send_request_locked(c, req_obs);

				std::vector<uint8_t> req_inp;
				pb_put_msg(req_inp, 19, empty_sub);
				grpc_send_request_locked(c, req_inp);

				if (c->st->watch_x1_logs || c->st->hw_lsr_enabled) {
					std::vector<uint8_t> wl_sub;
					// Subscribe at WARNING (4) when hw_lsr_enabled to catch NRPerception NaN warnings
					// with zero normal-operation overhead, or VERBOSE (1) when AURA_WATCH_X1_LOGS=1.
					pb_put_uint(wl_sub, 1, c->st->watch_x1_logs ? 1 : 4);
					std::vector<uint8_t> req_wl;
					pb_put_msg(req_wl, 12, wl_sub);
					grpc_send_request_locked(c, req_wl);
				}
			}

			// 4. Sync system clock (field 4) + PTP (field 10), power NORMAL (field 36), LSR transport (field 38)
			{
				struct timeval tv = {};
				::gettimeofday(&tv, nullptr);
				uint64_t now_ms =
				    static_cast<uint64_t>(tv.tv_sec) * 1000ULL + static_cast<uint64_t>(tv.tv_usec / 1000);
				std::vector<uint8_t> st_msg;
				pb_put_uint(st_msg, 1, now_ms);
				pb_put_str(st_msg, 2, "Etc/UTC");
				std::vector<uint8_t> req_st_sub;
				pb_put_msg(req_st_sub, 1, st_msg);
				std::vector<uint8_t> req_st;
				pb_put_msg(req_st, 4, req_st_sub);
				grpc_send_request_locked(c, req_st);

				send_ptp_sync_request_locked(c);

				std::vector<uint8_t> pwr_sub; // power_status = 0 (NORMAL)
				std::vector<uint8_t> req_pwr;
				pb_put_msg(req_pwr, 36, pwr_sub);
				grpc_send_request_locked(c, req_pwr);

				if (!c->st->hw_lsr_enabled) {
					send_lsr_transport_locked(c, 1 /* LSR_LOCATION_HOST */);
				}
			}

			// 5. Fetch per-unit factory left/right FORMAT_V1_CBC distortion meshes when using host distortion
			if (!c->st->hw_lsr_enabled) {
				for (int eye = 0; eye < 2; ++eye) {
					std::vector<uint8_t> blob_id;
					if (eye != 0) {
						pb_put_uint(blob_id, 2, static_cast<uint64_t>(eye)); // local_id
					}
					std::vector<uint8_t> blob_sub;
					pb_put_msg(blob_sub, 2, blob_id); // ReceiveBlobRequest.id is field 2!
					std::vector<uint8_t> req_blob;
					pb_put_msg(req_blob, 16, blob_sub);
					int64_t brid = grpc_send_request_locked(c, req_blob);
					if (eye == 0) {
						left_blob_rid = brid;
					} else {
						right_blob_rid = brid;
					}
				}
			}

			// 6. Subscribe to gRPC IMU stream (sensor 1 & 2) at 1000 us (1 kHz, batch_size_us = 0, matching
			// Puck `FramesHostSensorHal`)! NOTE: X1 Leopard maps `sampling_period_us` directly into hardware
			// `NRImuSetFrequency(imu: 2, ...)` — previously passing 50,000 us throttled the physical ICM-45686
			// (`IMU: 2`, used by both on-chip `nr_perception_head_tracking_remote` and USB EP 0x87!) down to 125 Hz.
			{
				uint64_t period_us = 1000;
				std::vector<uint8_t> sreq_sub;
				for (int sid : {1, 2}) {
					std::vector<uint8_t> params;
					pb_put_uint(params, 1, period_us);
					std::vector<uint8_t> entry;
					pb_put_uint(entry, 1, static_cast<uint64_t>(sid));
					pb_put_msg(entry, 2, params);
					pb_put_msg(sreq_sub, 1, entry);
				}
				std::vector<uint8_t> req_sens;
				pb_put_msg(req_sens, 15, sreq_sub);
				grpc_send_request_locked(c, req_sens);
			}
		}

		os_mutex_lock(&c->st->mutex);
		c->st->grpc_connected = true;
		os_mutex_unlock(&c->st->mutex);

		U_LOG_IFL_I(c->st->log_level,
		            "XREAL Aura: connected to Frames TLS 1.3 gRPC at [%s%%%s]:%u (LSR=%s, OLED burn-in guard active)",
		            ep.addr_str.c_str(), ep.iface.c_str(), ep.port,
		            c->st->hw_lsr_enabled ? "FRAMES/PIXELS" : "HOST");

		sync_desired_display_controls(c);

		std::vector<uint8_t> h2_rx;
		h2_rx.reserve(131072);
		size_t h2_rx_pos = 0;
		std::vector<uint8_t> grpc_rx;
		grpc_rx.reserve(65536);
		size_t grpc_rx_pos = 0;
		uint8_t tls_chunk[65536];
		uint64_t init_now_ns = os_monotonic_get_ns();
		uint64_t next_ping_ns = init_now_ns + UINT64_C(2000000000);
		uint64_t next_ctrl_sync_ns = init_now_ns + UINT64_C(50000000);
		uint32_t unacked_conn_bytes = 0;
		uint32_t unacked_stream1_bytes = 0;
		bool stream_alive = true;

		while (stream_alive && !c->stop_flag.load() && !c->reconnect_flag.load()) {
			uint64_t now_ns = os_monotonic_get_ns();
			if (c->notify_flag.exchange(false) || now_ns >= next_ctrl_sync_ns) {
				sync_desired_display_controls(c);
				next_ctrl_sync_ns = now_ns + UINT64_C(50000000);
			}

			// Check periodic keepalive & 60s force-unblank expiry
			if (now_ns >= next_ping_ns) {
				std::lock_guard<std::mutex> iolk(c->io_mu);
				if (c->ssl && c->h2_ready) {
					std::vector<uint8_t> ping_sub;
					pb_put_uint(ping_sub, 1, aura_shared_to_lsr_clock_ns(c->st, now_ns));
					pb_put_str(ping_sub, 2, "monado-keepalive");
					std::vector<uint8_t> req_ping;
					pb_put_msg(req_ping, 3, ping_sub);
					grpc_send_request_locked(c, req_ping);
				}
				next_ping_ns = now_ns + UINT64_C(2000000000);
			}

			// Drain all immediately available TLS records (up to 64 KiB per read) so X1 Leopard's
			// 1 kHz SendImuData stream never experiences TCP receive-window backpressure.
			if (SSL_pending(ssl) == 0) {
				struct pollfd pfd = {};
				pfd.fd = fd;
				pfd.events = POLLIN;
				int prc = ::poll(&pfd, 1, 25 /* ms */);
				if (prc == 0) {
					if (SSL_get_shutdown(ssl) != 0) {
						stream_alive = false;
					}
					continue;
				}
				if (prc < 0) {
					if (errno == EINTR) {
						continue;
					}
					stream_alive = false;
					break;
				}
			}

			do {
				int r = SSL_read(ssl, tls_chunk, sizeof(tls_chunk));
				if (r <= 0) {
					int err = SSL_get_error(ssl, r);
					if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
						break;
					}
					stream_alive = false;
					break;
				}
				h2_rx.insert(h2_rx.end(), tls_chunk, tls_chunk + r);
			} while (SSL_pending(ssl) > 0 && h2_rx.size() - h2_rx_pos < 262144 && !c->stop_flag.load());

			if (!stream_alive) {
				break;
			}

			// Parse all complete HTTP/2 frames currently buffered in h2_rx[h2_rx_pos..end]
			while (stream_alive && h2_rx.size() - h2_rx_pos >= 9) {
				const uint8_t *hdr = h2_rx.data() + h2_rx_pos;
				uint32_t flen = (static_cast<uint32_t>(hdr[0]) << 16) |
				                (static_cast<uint32_t>(hdr[1]) << 8) | static_cast<uint32_t>(hdr[2]);
				uint8_t ftype = hdr[3];
				uint8_t fflags = hdr[4];
				uint32_t fsid = ((static_cast<uint32_t>(hdr[5]) << 24) |
				                 (static_cast<uint32_t>(hdr[6]) << 16) |
				                 (static_cast<uint32_t>(hdr[7]) << 8) | static_cast<uint32_t>(hdr[8])) &
				                0x7FFFFFFFu;

				if (flen > 8 * 1024 * 1024) {
					stream_alive = false;
					break;
				}
				if (h2_rx.size() - h2_rx_pos < 9 + flen) {
					break; // Wait for remainder of HTTP/2 frame payload
				}

				const uint8_t *payload = hdr + 9;
				h2_rx_pos += 9 + flen;

				if (ftype == H2_SETTINGS) {
					if ((fflags & H2_FLAG_ACK) == 0) {
						std::lock_guard<std::mutex> iolk(c->io_mu);
						for (size_t i = 0; i + 6 <= flen; i += 6) {
							uint16_t sk =
							    (static_cast<uint16_t>(payload[i]) << 8) | payload[i + 1];
							uint32_t sv = (static_cast<uint32_t>(payload[i + 2]) << 24) |
							              (static_cast<uint32_t>(payload[i + 3]) << 16) |
							              (static_cast<uint32_t>(payload[i + 4]) << 8) |
							              payload[i + 5];
							if (sk == 0x0005 && sv >= 16384) {
								c->peer_max_frame = sv;
							}
						}
						h2_send_frame_locked(c->ssl, H2_SETTINGS, H2_FLAG_ACK, 0, nullptr, 0);
					}
				} else if (ftype == H2_PING) {
					if ((fflags & H2_FLAG_ACK) == 0 && flen == 8) {
						std::lock_guard<std::mutex> iolk(c->io_mu);
						h2_send_frame_locked(c->ssl, H2_PING, H2_FLAG_ACK, 0, payload, 8);
					}
				} else if (ftype == H2_DATA) {
					if (flen > 0) {
						unacked_conn_bytes += flen;
						if (fsid == 1) {
							unacked_stream1_bytes += flen;
						}
						if (unacked_conn_bytes >= 65536u || (fsid != 1 && fsid > 0)) {
							std::lock_guard<std::mutex> iolk(c->io_mu);
							if (unacked_conn_bytes > 0) {
								uint8_t wupd[4] = {
								    static_cast<uint8_t>((unacked_conn_bytes >> 24) & 0xFF),
								    static_cast<uint8_t>((unacked_conn_bytes >> 16) & 0xFF),
								    static_cast<uint8_t>((unacked_conn_bytes >> 8) & 0xFF),
								    static_cast<uint8_t>(unacked_conn_bytes & 0xFF),
								};
								h2_send_frame_locked(c->ssl, H2_WINDOW_UPDATE, 0, 0, wupd, 4);
								unacked_conn_bytes = 0;
							}
							if (unacked_stream1_bytes > 0) {
								uint8_t swupd[4] = {
								    static_cast<uint8_t>((unacked_stream1_bytes >> 24) & 0xFF),
								    static_cast<uint8_t>((unacked_stream1_bytes >> 16) & 0xFF),
								    static_cast<uint8_t>((unacked_stream1_bytes >> 8) & 0xFF),
								    static_cast<uint8_t>(unacked_stream1_bytes & 0xFF),
								};
								h2_send_frame_locked(c->ssl, H2_WINDOW_UPDATE, 0, 1, swupd, 4);
								unacked_stream1_bytes = 0;
							}
							if (fsid != 1 && fsid > 0) {
								uint8_t owupd[4] = {
								    static_cast<uint8_t>((flen >> 24) & 0xFF),
								    static_cast<uint8_t>((flen >> 16) & 0xFF),
								    static_cast<uint8_t>((flen >> 8) & 0xFF),
								    static_cast<uint8_t>(flen & 0xFF),
								};
								h2_send_frame_locked(c->ssl, H2_WINDOW_UPDATE, 0, fsid, owupd, 4);
							}
						}
					}
					size_t pos = 0;
					size_t end = flen;
					if ((fflags & H2_FLAG_PADDED) && flen > 0) {
						uint8_t pad = payload[0];
						pos += 1;
						if (end >= pos + pad) {
							end -= pad;
						}
					}
					if (fsid == 1 && end > pos) {
						grpc_rx.insert(grpc_rx.end(), payload + pos, payload + end);
						while (grpc_rx.size() - grpc_rx_pos >= 5) {
							const uint8_t *gh = grpc_rx.data() + grpc_rx_pos;
							uint8_t comp = gh[0];
							uint32_t mlen = (static_cast<uint32_t>(gh[1]) << 24) |
							                (static_cast<uint32_t>(gh[2]) << 16) |
							                (static_cast<uint32_t>(gh[3]) << 8) |
							                static_cast<uint32_t>(gh[4]);
							if (grpc_rx.size() - grpc_rx_pos < 5 + mlen) {
								break;
							}
							if (comp == 0) {
								parse_response_from_frames(c, gh + 5, mlen,
								                           left_blob_rid, right_blob_rid);
							}
							grpc_rx_pos += 5 + mlen;
						}
						if (grpc_rx_pos == grpc_rx.size()) {
							grpc_rx.clear();
							grpc_rx_pos = 0;
						} else if (grpc_rx_pos >= 32768) {
							grpc_rx.erase(grpc_rx.begin(), grpc_rx.begin() + grpc_rx_pos);
							grpc_rx_pos = 0;
						}
					}
					if (fflags & H2_FLAG_END_STREAM) {
						stream_alive = false;
					}
				} else if (ftype == H2_RST_STREAM || ftype == H2_GOAWAY) {
					stream_alive = false;
				}
			}

			if (h2_rx_pos == h2_rx.size()) {
				h2_rx.clear();
				h2_rx_pos = 0;
			} else if (h2_rx_pos >= 65536) {
				h2_rx.erase(h2_rx.begin(), h2_rx.begin() + h2_rx_pos);
				h2_rx_pos = 0;
			}
		}

		os_mutex_lock(&c->st->mutex);
		c->st->grpc_connected = false;
		c->st->display_power_enabled = false;
		os_mutex_unlock(&c->st->mutex);

		bool was_rebounce = c->reconnect_flag.load();
		{
			std::lock_guard<std::mutex> iolk(c->io_mu);
			close_connection_locked(c);
		}

		if (was_rebounce) {
			for (int w = 0; w < 360 && !c->stop_flag.load(); ++w) {
				bool done = false;
				os_mutex_lock(&c->st->mutex);
				done = (!c->st->request_shielded_rebounce && !c->st->rebounce_in_progress &&
				        c->st->boot_was_shielded);
				os_mutex_unlock(&c->st->mutex);
				if (done) {
					break;
				}
				::usleep(50000);
			}
		}
	}
}

} // namespace

extern "C" struct aura_grpc_client *
aura_grpc_client_start(struct aura_shared_state *st)
{
	install_emergency_blank_hooks_once();

	auto *c = new aura_grpc_client();
	c->st = st;
	{
		std::lock_guard<std::mutex> lk(g_emergency_mu);
		g_active_client = c;
	}
	c->worker = std::thread(run_grpc_worker, c);
	return c;
}

extern "C" void
aura_grpc_client_notify(struct aura_grpc_client *client)
{
	if (!client) {
		return;
	}
	client->notify_flag.store(true);
}

extern "C" void
aura_grpc_client_stop_and_blank(struct aura_grpc_client *client)
{
	if (!client) {
		return;
	}

	// Signal worker to stop FIRST so it never re-sends LSR_LOCATION_FRAMES after we park!
	client->stop_flag.store(true);

	// Synchronously park X1 in LSR_LOCATION_HOST and blank OLEDs BEFORE closing HTTP/2 stream!
	{
		std::lock_guard<std::mutex> iolk(client->io_mu);
		if (client->ssl && client->h2_ready) {
			(void)send_lsr_transport_locked(client, 1 /* LSR_LOCATION_HOST */);
			(void)send_power_mode_locked(client, 1 /* DISPLAY_DISABLED */);
			::usleep(35000);
			(void)h2_send_frame_locked(client->ssl, H2_DATA, H2_FLAG_END_STREAM, 1, nullptr, 0);
			::usleep(15000);
			U_LOG_IFL_I(client->st->log_level,
			            "XREAL Aura SAFETY: explicitly sent DISPLAY_DISABLED + LSR_LOCATION_HOST on session shutdown");
		}
	}

	if (client->worker.joinable()) {
		client->worker.join();
	}

	{
		std::lock_guard<std::mutex> lk(g_emergency_mu);
		if (g_active_client == client) {
			g_active_client = nullptr;
		}
	}

	{
		std::lock_guard<std::mutex> iolk(client->io_mu);
		close_connection_locked(client);
	}
	delete client;
}
