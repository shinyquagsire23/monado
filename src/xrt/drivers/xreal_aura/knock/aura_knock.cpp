// Copyright 2021 Asahi Linux Contributors
// Copyright 2026 XREAL Aura macOS OpenXR Contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * aura_knock - send the XREAL Aura "full personality" unstructured VDM
 * (0x33180001, plain SOP, no reply expected) from an Apple Silicon Mac.
 *
 * Derived from https://github.com/AsahiLinux/macvdmtool (which is based on
 * https://github.com/osy/ThunderboltPatcher). Talks to the Mac's USB-PD
 * controller (Apple "ACE", TPS6598x-like host interface) through AppleHPMLib.
 *
 * Critical timing constraint (verified from X1 tcpm.log / kernel.log + live ACE traces):
 *   - 0x33180001 MUST arrive BEFORE `Discover Modes` (SVID 0xff01 cmd 3, t ≈ 0.532s)!
 *   - Without 0x33180001 prior to Discover Modes, X1 advertises DP VDO 0x0405
 *     (Pin Assignment C = 4-lane DP, 0 USB3 SuperSpeed lanes -> 9-iface USB 2.0 mode).
 *   - With 0x33180001 prior to Discover Modes, X1 latches /proc/typec_host="halo",
 *     advertises DP VDO 0x0805 (Pin Assignment D = 2-lane DP + 2-lane USB3 5 Gbps),
 *     and brings up the 13-interface SuperSpeed Android XR ("halo") composite gadget
 *     plus the TLS 1.3 gRPC server on [fe80::...%ncm]:50052.
 *   - Apple ACE transmits `VDMs` directly in normal `APP ` mode (no `DBMa` needed),
 *     and after an ACE `'Gaid'` reset there is a ~100 ms window where Discover Identity
 *     has completed (`DP status == 0x00`) before Discover Modes runs.
 */

#include "AppleHPMLib.h"
#include "ssops.h"

#include <AvailabilityMacros.h>
#include <CoreFoundation/CFNumber.h>
#include <CoreFoundation/CFString.h>
#include <IOKit/IOKitLib.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

#if !defined(MAC_OS_VERSION_12_0) || (MAC_OS_X_VERSION_MIN_REQUIRED < MAC_OS_VERSION_12_0)
#define AURA_IOMAINPORT kIOMasterPortDefault
#else
#define AURA_IOMAINPORT kIOMainPortDefault
#endif

#define XREAL_VID 0x3318u
#define KNOCK_VDO 0x33180001u

/* TPS6598x-style register map, as used by macvdmtool / Asahi's tipd notes */
#define REG_MODE 0x03
#define REG_CMD1 0x08
#define REG_DATA1 0x09
#define REG_STATUS 0x1a
#define REG_POWER_STATUS 0x3f
#define REG_RX_IDENTITY_SOP 0x48
#define REG_RX_VDM 0x4d
#define REG_DP_STATUS 0x58

static constexpr uint32_t
hpm_fourcc(char a, char b, char c, char d)
{
	return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
	       static_cast<uint32_t>(static_cast<uint8_t>(d));
}

static constexpr uint32_t CMD_DBMa = hpm_fourcc('D', 'B', 'M', 'a');
static constexpr uint32_t CMD_LOCK = hpm_fourcc('L', 'O', 'C', 'K');
static constexpr uint32_t CMD_Gaid = hpm_fourcc('G', 'a', 'i', 'd');
static constexpr uint32_t CMD_VDMs = hpm_fourcc('V', 'D', 'M', 's');

static volatile sig_atomic_t g_stop = 0;

static void
on_sigint(int)
{
	g_stop = 1;
}

static int64_t
mono_ms()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct failure : public std::runtime_error
{
	explicit failure(const std::string &x) : std::runtime_error(x) {}
};

static std::string
hexdump(const std::string &s, size_t n)
{
	std::string out;
	char b[4];
	for (size_t i = 0; i < n && i < s.size(); i++) {
		snprintf(b, sizeof(b), "%02x ", static_cast<uint8_t>(s[i]));
		out += b;
	}
	return out;
}

static uint32_t
le32(const std::string &s, size_t off)
{
	if (off + 4 > s.size())
		return 0;
	return static_cast<uint8_t>(s[off]) | (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 1])) << 8) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 2])) << 16) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 3])) << 24);
}

static std::string
fourcc(uint32_t v)
{
	std::string s;
	for (int i = 3; i >= 0; i--) {
		char c = static_cast<char>((v >> (i * 8)) & 0xff);
		s += (c >= 0x20 && c < 0x7f) ? c : '.';
	}
	return s;
}

static bool
getCFInt(io_registry_entry_t entry, CFStringRef key, int32_t &out)
{
	CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
	if (!ref)
		return false;
	bool ok = false;
	if (CFGetTypeID(ref) == CFNumberGetTypeID())
		ok = CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt32Type, &out);
	CFRelease(ref);
	return ok;
}

static std::string
getCFStr(io_registry_entry_t entry, CFStringRef key)
{
	CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
	if (!ref)
		return "";
	std::string out;
	if (CFGetTypeID(ref) == CFStringGetTypeID()) {
		char buf[256] = {0};
		if (CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf), kCFStringEncodingUTF8))
			out = buf;
	}
	CFRelease(ref);
	return out;
}

/*
 * Inspect macOS IOKit USB tree for enumerated XREAL (0x3318) devices.
 * Returns max interface count found across XREAL devices (13 = Halo SuperSpeed,
 * 9 = standalone USB 2.0 external-display mode, 0 = none).
 */
static int
QueryXrealUsbMaxInterfaces(bool print = true)
{
	io_iterator_t iter = 0;
	if (IOServiceGetMatchingServices(AURA_IOMAINPORT, IOServiceMatching("IOUSBHostDevice"), &iter) !=
	    kIOReturnSuccess)
		return 0;

	int found = 0, maxIfaces = 0;
	io_service_t dev;
	while ((dev = IOIteratorNext(iter))) {
		int32_t vid = 0, pid = 0, bcd = 0;
		if (getCFInt(dev, CFSTR("idVendor"), vid) && static_cast<uint32_t>(vid) == XREAL_VID) {
			getCFInt(dev, CFSTR("idProduct"), pid);
			getCFInt(dev, CFSTR("bcdDevice"), bcd);
			std::string prod = getCFStr(dev, CFSTR("USB Product Name"));
			if (prod.empty())
				prod = getCFStr(dev, CFSTR("kUSBProductString"));

			int ifaces = 0;
			io_iterator_t citer = 0;
			if (IORegistryEntryCreateIterator(dev, kIOServicePlane, kIORegistryIterateRecursively,
			                                  &citer) == kIOReturnSuccess) {
				io_registry_entry_t child;
				while ((child = IOIteratorNext(citer))) {
					if (IOObjectConformsTo(child, "IOUSBHostInterface"))
						ifaces++;
					IOObjectRelease(child);
				}
				IOObjectRelease(citer);
			}

			if (ifaces > maxIfaces)
				maxIfaces = ifaces;
			if (print) {
				/*
				 * Standalone external-display mode enumerates 9 USB 2.0 interfaces.
				 * Full Halo / Android XR mode enumerates 13 USB 3.1 SuperSpeed interfaces
				 * (including 2 UVC cameras + com.google.frames-protocol + IMU + CDC-NCM).
				 */
				bool fullMode = (ifaces >= 12);
				printf("  USB enumerated: VID=0x%04x PID=0x%04x bcdDevice=0x%04x interfaces=%d "
				       "product=\"%s\" -> %s\n",
				       vid, pid, bcd, ifaces, prod.c_str(),
				       fullMode ? "FULL ANDROID XR (HALO) PERSONALITY! (13-iface SuperSpeed)"
				                : "standalone external-display personality (9-iface USB 2.0)");
			}
			found++;
		}
		IOObjectRelease(dev);
	}
	IOObjectRelease(iter);
	if (print && !found)
		printf("  USB enumerated: (no VID 0x3318 USB device currently registered in IOKit)\n");
	return maxIfaces;
}

struct HPMPort
{
	IOCFPlugInInterface **plugin = nullptr;
	AppleHPMLib **device = nullptr;
	int32_t rid = -1;
	std::string path;
	bool enteredDBMa = false;
	bool stayDBMa = false;
	const uint64_t chip = 0;

	HPMPort(io_service_t service, int32_t port_rid, std::string port_path) : rid(port_rid), path(port_path)
	{
		SInt32 score;
		IOReturn ret = IOCreatePlugInInterfaceForService(service, kAppleHPMLibType,
		                                                 kIOCFPlugInInterfaceID, &plugin, &score);
		if (ret != kIOReturnSuccess) {
			char b[96];
			snprintf(b, sizeof(b), "IOCreatePlugInInterfaceForService failed (0x%08x)%s", ret,
			         geteuid() ? " - try sudo" : "");
			throw failure(b);
		}
		HRESULT res = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kAppleHPMLibInterface),
		                                        reinterpret_cast<LPVOID *>(&device));
		if (res != S_OK)
			throw failure("QueryInterface failed");
	}

	~HPMPort()
	{
		if (plugin) {
			if (enteredDBMa && !stayDBMa) {
				printf("Exiting DBMa mode on RID %d... ", rid);
				printf(command(CMD_DBMa, std::string("\x00", 1)) == 0 ? "OK\n" : "Failed\n");
			}
			IODestroyPlugInInterface(plugin);
		}
	}

	std::string
	readRegister(uint8_t dataAddr)
	{
		std::string ret;
		ret.resize(64);
		uint64_t rlen = 0;
		IOReturn x = (*device)->Read(device, chip, dataAddr, &ret[0], 64, 0, &rlen);
		if (x != 0) {
			char b[96];
			snprintf(b, sizeof(b), "read of register 0x%02x failed (0x%08x)%s", dataAddr, x,
			         geteuid() ? " - try sudo" : "");
			throw failure(b);
		}
		return ret;
	}

	/* Returns 0 on success, >0 = task result code from the chip, <0 = IOReturn error/timeout. */
	int
	command(uint32_t cmd, const std::string &args = "", bool verbose = false)
	{
		if (args.length()) {
			IOReturn w = (*device)->Write(device, chip, REG_DATA1, args.data(), args.length(), 0);
			if (w && verbose)
				printf("[data write 0x%08x] ", w);
		}
		IOReturn ret = (*device)->Command(device, chip, cmd, 0);
		if (ret) {
			if (verbose)
				printf("[Command() 0x%08x] ", ret);
			return -1;
		}
		auto res = readRegister(REG_DATA1);
		if (verbose)
			printf("[result %s] ", hexdump(res, 8).c_str());
		return res[0] & 0xfu;
	}

	std::string
	mode()
	{
		auto res = readRegister(REG_MODE);
		return res.substr(0, 4);
	}

	bool
	connected()
	{
		return readRegister(REG_POWER_STATUS)[0] & 1;
	}

	/* true if connected and Mac is sourcing VBUS (bit0=1, bit1=0). */
	bool
	connectedAsSource()
	{
		uint8_t b = static_cast<uint8_t>(readRegister(REG_POWER_STATUS)[0]);
		return (b & 3) == 1;
	}

	uint8_t
	dpStatusByte()
	{
		return static_cast<uint8_t>(readRegister(REG_DP_STATUS)[0]);
	}

	/* DP Configure Pin Assignment byte from REG_DP_STATUS (0x04 = Pin C 4-lane DP, 0x08 = Pin D 2-lane DP + USB3). */
	uint8_t
	dpPinAssignment()
	{
		auto dp = readRegister(REG_DP_STATUS);
		return static_cast<uint8_t>(dp[10]);
	}

	/* Partner VID from the cached Discover Identity ACK (ID Header VDO), 0 if none. */
	uint32_t
	partnerVid()
	{
		auto id = readRegister(REG_RX_IDENTITY_SOP);
		if ((static_cast<uint8_t>(id[0]) & 7) == 0)
			return 0;
		return le32(id, 1) & 0xffff;
	}

	void
	dump()
	{
		auto ps = readRegister(REG_POWER_STATUS);
		bool conn = ps[0] & 1;
		printf("RID %d  mode=%s  connection=%s\n", rid, mode().c_str(),
		       conn ? ((ps[0] & 2) ? "Sink (Mac is sinking)" : "Source (Mac is sourcing)") : "None");
		printf("  path: %s\n", path.c_str());
		if (!conn)
			return;
		auto id = readRegister(REG_RX_IDENTITY_SOP);
		int n = static_cast<uint8_t>(id[0]) & 7;
		printf("  rx identity (%d VDOs):", n);
		for (int i = 0; i < n && i < 6; i++)
			printf(" %08x", le32(id, 1 + 4 * i));
		printf("%s\n", (n && (le32(id, 1) & 0xffff) == XREAL_VID) ? "   <-- XREAL" : "");
		printf("  status   0x1a: %s\n", hexdump(readRegister(REG_STATUS), 8).c_str());
		printf("  rx vdm   0x4d: %s\n", hexdump(readRegister(REG_RX_VDM), 29).c_str());
		printf("  dp stat  0x58: %s\n", hexdump(readRegister(REG_DP_STATUS), 16).c_str());
	}
};

static uint32_t
GetUnlockKey(bool quiet = false)
{
	CFMutableDictionaryRef matching = IOServiceMatching("IOPlatformExpertDevice");
	io_service_t service = IOServiceGetMatchingService(AURA_IOMAINPORT, matching);
	if (!service)
		throw failure("IOServiceGetMatchingService failed (IOPED)");
	io_name_t name;
	kern_return_t kr = IORegistryEntryGetName(service, name);
	IOObjectRelease(service);
	if (kr != kIOReturnSuccess)
		throw failure("IORegistryEntryGetName failed (IOPED)");
	if (!quiet)
		printf("Mac type: %s\n", name);
	return (static_cast<uint32_t>(static_cast<uint8_t>(name[0])) << 24) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(name[1])) << 16) |
	       (static_cast<uint32_t>(static_cast<uint8_t>(name[2])) << 8) |
	       static_cast<uint32_t>(static_cast<uint8_t>(name[3]));
}

static std::vector<std::unique_ptr<HPMPort>>
FindPorts()
{
	std::vector<std::unique_ptr<HPMPort>> ports;
	io_iterator_t iter = 0;
	if (IOServiceGetMatchingServices(AURA_IOMAINPORT, IOServiceMatching("AppleHPM"), &iter) !=
	    kIOReturnSuccess)
		throw failure("IOServiceGetMatchingServices failed");

	io_service_t dev;
	while ((dev = IOIteratorNext(iter))) {
		io_string_t pathName = {0};
		IORegistryEntryGetPath(dev, kIOServicePlane, pathName);
		int32_t rid = -1;
		CFNumberRef data = static_cast<CFNumberRef>(
		    IORegistryEntryCreateCFProperty(dev, CFSTR("RID"), kCFAllocatorDefault, 0));
		if (data) {
			CFNumberGetValue(data, kCFNumberSInt32Type, &rid);
			CFRelease(data);
		}
		try {
			ports.push_back(std::make_unique<HPMPort>(dev, rid, pathName));
		} catch (failure &e) {
			fprintf(stderr, "RID %d: %s\n", rid, e.what());
		}
		IOObjectRelease(dev);
	}
	IOObjectRelease(iter);
	if (ports.empty())
		throw failure("No usable AppleHPM devices");
	return ports;
}

static HPMPort &
PickPort(std::vector<std::unique_ptr<HPMPort>> &ports, int wantRid)
{
	if (wantRid >= 0) {
		for (auto &p : ports)
			if (p->rid == wantRid)
				return *p;
		throw failure("No AppleHPM port with that RID");
	}
	HPMPort *xreal = nullptr, *onlyConn = nullptr;
	int nconn = 0;
	for (auto &p : ports) {
		if (!p->connected())
			continue;
		nconn++;
		onlyConn = p.get();
		if (p->partnerVid() == XREAL_VID)
			xreal = p.get();
	}
	if (xreal)
		return *xreal;
	if (nconn == 1) {
		printf("No port reports partner VID 0x3318; using the only connected port.\n");
		return *onlyConn;
	}
	throw failure(nconn ? "Several ports connected and none identifies as XREAL; pass --rid N"
	                    : "No connected port found");
}

static bool
EnterDBMa(HPMPort &p, uint32_t key, bool allowGaid = true, bool verbose = true)
{
	if (p.mode() == "DBMa")
		return true;
	if (verbose)
		printf("Unlocking (key '%s')... ", fourcc(key).c_str());
	std::stringstream args;
	put(args, key);
	if (p.command(CMD_LOCK, args.str(), verbose)) {
		if (!allowGaid) {
			if (verbose)
				printf("LOCK rejected\n");
			return false;
		}
		if (verbose)
			printf("failed, trying reset (Gaid)... ");
		if (p.command(CMD_Gaid, "", verbose))
			throw failure("Failed to unlock device");
		if (verbose)
			printf("OK. Unlocking... ");
		if (p.command(CMD_LOCK, args.str(), verbose))
			throw failure("Failed to unlock device");
	}
	if (verbose)
		printf("OK\nEntering DBMa mode... ");
	if (p.command(CMD_DBMa, std::string("\x01", 1), verbose)) {
		if (!allowGaid)
			return false;
		throw failure("Failed to enter DBMa mode");
	}
	p.enteredDBMa = true;
	std::string m = p.mode();
	if (verbose)
		printf("mode=%s\n", m.c_str());
	if (m != "DBMa") {
		if (!allowGaid)
			return false;
		throw failure("Failed to enter DBMa mode");
	}
	return true;
}

/* Fire-and-forget VDM. sop: 0=SOP 1=SOP' 2=SOP'' 3=SOP*_Debug (TPS6598x VDMs encoding). */
static int
SendVDM(HPMPort &p, int sop, const std::vector<uint32_t> &vdos, bool verbose = true)
{
	std::stringstream args;
	put(args, static_cast<uint8_t>(((sop & 3) << 4) | (vdos.size() & 7)));
	for (uint32_t v : vdos)
		put(args, v);
	return p.command(CMD_VDMs, args.str(), verbose);
}

static std::string
parseHex(const char *s)
{
	std::string out;
	size_t n = strlen(s);
	if (n % 2)
		throw failure("hex args need an even number of digits");
	for (size_t i = 0; i < n; i += 2)
		out += static_cast<char>(strtoul(std::string(s + i, 2).c_str(), nullptr, 16));
	return out;
}

/*
 * Issue 'Gaid' on port `p`, wait for the port's cached Discover Identity to clear
 * (or disconnect), and then tight-poll at 1 ms to fire `0x33180001` in APP mode the
 * INSTANT `partnerVid() == 0x3318` (or `connectedAsSource()`) comes back up —
 * BEFORE ACE runs `Discover Modes` (`dpStatusByte() == 0x00`)!
 */
static bool
BounceAndKnockPreDiscoverModes(HPMPort &p, int sop, const std::vector<uint32_t> &vdos)
{
	printf("  Issuing ACE reset ('Gaid') on RID %d to catch pre-Discover-Modes window...\n  ", p.rid);
	int gr = p.command(CMD_Gaid, "", true);
	printf("-> Gaid rc=%d\n", gr);
	fflush(stdout);

	int64_t tStart = mono_ms();
	/* Phase 1: wait up to 2.5 s for disconnect or cached RX identity to clear */
	bool sawClear = false;
	while (mono_ms() - tStart < 2500 && !g_stop) {
		try {
			if (!p.connected() || p.partnerVid() == 0) {
				sawClear = true;
				break;
			}
		} catch (...) {
			sawClear = true;
			break;
		}
		usleep(2000);
	}
	printf("  [+%lld ms] Port reset clear=%d; tight-polling for attach / Discover Identity...\n",
	       static_cast<long long>(mono_ms() - tStart), sawClear ? 1 : 0);
	fflush(stdout);

	/* Phase 2: tight-poll every 1 ms until XREAL identity appears (while DP status == 0x00!) */
	bool knocked = false;
	while (mono_ms() - tStart < 6000 && !g_stop) {
		uint32_t vid = 0;
		try {
			vid = p.partnerVid();
		} catch (...) {
			usleep(1000);
			continue;
		}
		if (vid == XREAL_VID) {
			int64_t tHit = mono_ms();
			uint8_t dpSt = 0xff;
			try {
				dpSt = p.dpStatusByte();
			} catch (...) {
			}
			printf("  [+%lld ms] XREAL identity detected (dp_status=0x%02x)! Firing APP VDMs "
			       "IMMEDIATELY...\n  ",
			       static_cast<long long>(tHit - tStart), dpSt);
			fflush(stdout);
			/*
			 * NOTE: Right after Gaid, Command('VDMs') may return -1 (0xe00002d6 = kIOReturnTimeout)
			 * while ACE drains its PD AMS queue, yet ACE DOES transmit the queued VDM on CC!
			 */
			int r1 = SendVDM(p, sop, vdos, true);
			printf("-> APP VDMs #1 rc=%d [+%lld ms]\n", r1, static_cast<long long>(mono_ms() - tStart));
			try {
				if (p.dpPinAssignment() == 0x00) {
					printf("  ");
					int r2 = SendVDM(p, sop, vdos, true);
					printf("-> APP VDMs #2 rc=%d [+%lld ms]\n", r2,
					       static_cast<long long>(mono_ms() - tStart));
				}
			} catch (...) {
			}
			knocked = true;
			break;
		}
		usleep(1000);
	}

	if (!knocked) {
		printf("  Timed out waiting for XREAL identity after Gaid.\n");
		return false;
	}

	/* Phase 3: Wait up to 6 s for Pin Assignment D (0x08) and 13-interface SuperSpeed USB */
	printf("  Waiting for DP Pin D (0x08) & 13-interface SuperSpeed USB enumeration...\n");
	fflush(stdout);
	int maxIf = 0;
	uint8_t pin = 0;
	for (int w = 0; w < 60 && !g_stop; w++) {
		usleep(100000);
		try {
			pin = p.dpPinAssignment();
		} catch (...) {
		}
		maxIf = QueryXrealUsbMaxInterfaces(/*print=*/false);
		if (pin == 0x08 && maxIf >= 12)
			break;
	}

	printf("--- RID %d state (+%lld ms) ---\n", p.rid, static_cast<long long>(mono_ms() - tStart));
	try {
		p.dump();
	} catch (failure &e) {
		printf("  (%s)\n", e.what());
	}
	maxIf = QueryXrealUsbMaxInterfaces(/*print=*/true);
	return (pin == 0x08) || (maxIf >= 12);
}

static int
WatchLoop(std::vector<std::unique_ptr<HPMPort>> &ports,
          int wantRid,
          int sop,
          const std::vector<uint32_t> &vdos,
          bool once,
          bool bounce)
{
	std::vector<HPMPort *> watchPorts;
	for (auto &p : ports) {
		if (wantRid >= 0 && p->rid != wantRid)
			continue;
		watchPorts.push_back(p.get());
	}
	if (watchPorts.empty())
		throw failure("No matching AppleHPM port to watch");

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sigint;
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);

	std::vector<bool> wasXreal(watchPorts.size(), false);
	std::vector<bool> wasSourceConn(watchPorts.size(), false);

	for (size_t i = 0; i < watchPorts.size(); i++) {
		HPMPort *p = watchPorts[i];
		bool src = p->connectedAsSource();
		bool isXr = src && (p->partnerVid() == XREAL_VID);
		wasSourceConn[i] = src;
		wasXreal[i] = isXr;

		if (isXr) {
			uint8_t pin = p->dpPinAssignment();
			int maxIf = QueryXrealUsbMaxInterfaces(/*print=*/true);
			if (pin == 0x08 && maxIf >= 12 && !bounce) {
				printf("RID %d is ALREADY in FULL ANDROID XR (HALO) Pin-D SuperSpeed mode!\n", p->rid);
				if (once)
					return 0;
			} else if (bounce) {
				printf("RID %d has XREAL in Pin 0x%02x (%d USB interfaces) — bouncing into Halo "
				       "mode...\n",
				       p->rid, pin, maxIf);
				bool ok = BounceAndKnockPreDiscoverModes(*p, sop, vdos);
				if (!ok && !g_stop) {
					printf("  First bounce landed in Pin C; retrying once...\n");
					ok = BounceAndKnockPreDiscoverModes(*p, sop, vdos);
				}
				if (once)
					return ok ? 0 : 1;
				wasXreal[i] = true;
				wasSourceConn[i] = true;
			} else {
				printf("RID %d already has XREAL in standalone mode (Pin 0x%02x). Unplug & replug "
				       "(or pass --bounce to switch without unplugging).\n",
				       p->rid, pin);
			}
		}
	}

	printf("\nWatching %zu AppleHPM port(s) at 1 ms intervals for fresh XREAL (0x3318) attach "
	       "(Ctrl-C to stop)...\n",
	       watchPorts.size());
	fflush(stdout);

	while (!g_stop) {
		for (size_t i = 0; i < watchPorts.size() && !g_stop; i++) {
			HPMPort *p = watchPorts[i];
			bool src = false;
			uint32_t vid = 0;
			try {
				src = p->connectedAsSource();
				if (src)
					vid = p->partnerVid();
			} catch (...) {
				continue;
			}

			if (!src) {
				if (wasXreal[i]) {
					printf("[RID %d] XREAL disconnected — armed for next attach.\n", p->rid);
					fflush(stdout);
				}
				wasSourceConn[i] = false;
				wasXreal[i] = false;
				continue;
			}

			/*
			 * On a brand-new Source attach (before Discover Identity even finishes,
			 * t ≈ 0.47s..0.52s!), fire an early speculative APP VDM right away so we
			 * beat ACE's hardware Discover Modes (t ≈ 0.532s).
			 */
			if (!wasSourceConn[i]) {
				wasSourceConn[i] = true;
				printf("\n[RID %d] New Source attach (vid=0x%04x, dp=0x%02x) — firing early APP "
				       "knock...\n  ",
				       p->rid, vid, p->dpStatusByte());
				SendVDM(*p, sop, vdos, true);
				printf("\n");
			}

			bool isXr = (vid == XREAL_VID);
			if (isXr && !wasXreal[i]) {
				int64_t t0 = mono_ms();
				wasXreal[i] = true;
				uint8_t dpSt = p->dpStatusByte();
				printf("[RID %d] +0 ms: XREAL identity confirmed (dp_status=0x%02x)!\n  ", p->rid,
				       dpSt);
				int r = SendVDM(*p, sop, vdos, true);
				printf("-> APP VDMs rc=%d [+%lld ms]\n", r, static_cast<long long>(mono_ms() - t0));

				/* Give ACE 250 ms to finish DP Configure and check whether we got Pin D (0x08) */
				usleep(250000);
				uint8_t pin = p->dpPinAssignment();
				if (pin != 0x08 && !g_stop) {
					printf("  [+%lld ms] Physical plug raced past Discover Modes (DP pin=0x%02x "
					       "Pin C); running Gaid bounce+knock to switch to Pin D...\n",
					       static_cast<long long>(mono_ms() - t0), pin);
					bool ok = BounceAndKnockPreDiscoverModes(*p, sop, vdos);
					if (!ok && !g_stop) {
						printf("  Retrying Gaid bounce+knock once...\n");
						ok = BounceAndKnockPreDiscoverModes(*p, sop, vdos);
					}
					if (once)
						return ok ? 0 : 1;
				} else {
					printf("  [+%lld ms] Direct Pin D (0x08) hit! Waiting for 13-interface "
					       "SuperSpeed USB...\n",
					       static_cast<long long>(mono_ms() - t0));
					for (int w = 0; w < 50 && !g_stop; w++) {
						usleep(100000);
						if (QueryXrealUsbMaxInterfaces(/*print=*/false) >= 12)
							break;
					}
					printf("--- RID %d state (+%lld ms) ---\n", p->rid,
					       static_cast<long long>(mono_ms() - t0));
					p->dump();
					QueryXrealUsbMaxInterfaces(/*print=*/true);
					if (once)
						return 0;
				}
				printf("\nStill watching (Ctrl-C to quit)...\n");
				fflush(stdout);
			}
		}
		usleep(1000);
	}

	printf("\nStopped watcher.\n");
	return 0;
}

static int
usage(const char *argv0)
{
	printf("Usage: sudo %s <command> [options]\n"
	       "Commands:\n"
	       "  list                 show every USB-PD port, its mode and partner identity\n"
	       "  watch                catch XREAL attach (or --bounce) before Discover Modes -> Pin D\n"
	       "  knock                send unstructured VDM 0x33180001 immediately on connected port\n"
	       "  cmd <4CC> [hexargs]  run a raw controller command (experiments; can drop the link)\n"
	       "Options:\n"
	       "  --rid N        use the AppleHPM port with this RID (default: auto / all in watch)\n"
	       "  --once         (watch) exit after unlocking XREAL into 13-iface Halo mode\n"
	       "  --bounce       (watch) reset port ('Gaid') & knock on re-attach if already plugged in\n"
	       "  --vdo HEX      VDO to send instead of 33180001 (repeatable, max 7)\n"
	       "  --sop N        0=SOP (default) 1=SOP' 2=SOP'' 3=SOP*_Debug\n"
	       "  --dbma MODE    auto (default), always, never (for manual knock/cmd)\n"
	       "  --stay         do not leave DBMa mode on exit\n"
	       "  --repeat N     send the VDM N times (default 1)\n",
	       argv0);
	return 1;
}

static int
main2(int argc, char **argv)
{
	if (argc < 2)
		return usage(argv[0]);

	std::string cmd = argv[1];
	if (cmd == "--help" || cmd == "-h" || cmd == "help")
		return usage(argv[0]);

	int rid = -1, sop = 0, repeat = 1;
	bool stay = false, once = false, bounce = false;
	std::string dbma = "auto";
	std::vector<uint32_t> vdos;
	std::vector<std::string> pos;

	for (int i = 2; i < argc; i++) {
		std::string a = argv[i];
		auto next = [&]() -> const char * {
			if (i + 1 >= argc)
				throw failure("missing value for " + a);
			return argv[++i];
		};
		if (a == "--rid")
			rid = atoi(next());
		else if (a == "--sop")
			sop = atoi(next());
		else if (a == "--repeat")
			repeat = atoi(next());
		else if (a == "--vdo")
			vdos.push_back(static_cast<uint32_t>(strtoul(next(), nullptr, 16)));
		else if (a == "--dbma")
			dbma = next();
		else if (a == "--stay")
			stay = true;
		else if (a == "--once")
			once = true;
		else if (a == "--bounce")
			bounce = true;
		else if (a.rfind("--", 0) == 0)
			return usage(argv[0]);
		else
			pos.push_back(a);
	}
	if (vdos.empty())
		vdos.push_back(KNOCK_VDO);
	if (vdos.size() > 7 || sop < 0 || sop > 3 || (dbma != "auto" && dbma != "always" && dbma != "never"))
		return usage(argv[0]);

	auto ports = FindPorts();
	for (auto &p : ports)
		p->stayDBMa = stay;

	if (cmd == "list") {
		for (auto &p : ports)
			p->dump();
		QueryXrealUsbMaxInterfaces(/*print=*/true);
		return 0;
	}

	if (cmd == "watch")
		return WatchLoop(ports, rid, sop, vdos, once, bounce);

	if (cmd != "knock" && cmd != "cmd")
		return usage(argv[0]);

	HPMPort &p = PickPort(ports, rid);
	printf("--- before ---\n");
	p.dump();
	if (!p.connected())
		throw failure("Nothing connected on that port");

	if (cmd == "cmd") {
		if (pos.empty() || pos[0].size() != 4)
			return usage(argv[0]);
		uint32_t cc = hpm_fourcc(pos[0][0], pos[0][1], pos[0][2], pos[0][3]);
		std::string args = pos.size() > 1 ? parseHex(pos[1].c_str()) : "";
		if (dbma == "always")
			EnterDBMa(p, GetUnlockKey());
		printf("Command '%s' (%zu arg bytes)... ", pos[0].c_str(), args.size());
		int r = p.command(cc, args, true);
		printf("-> %d\n", r);
		sleep(1);
		printf("--- after ---\n");
		p.dump();
		return r ? 1 : 0;
	}

	/* knock */
	printf("VDM: SOP type %d,", sop);
	for (uint32_t v : vdos)
		printf(" %08x", v);
	printf("\n");

	int r = -1;
	uint32_t key = (dbma == "always") ? GetUnlockKey() : 0;
	if (dbma == "always")
		EnterDBMa(p, key);
	for (int n = 0; n < repeat; n++) {
		printf("Sending in %s mode... ", p.mode().c_str());
		r = SendVDM(p, sop, vdos);
		printf("-> %s (%d)\n", r == 0 ? "accepted by controller" : "REJECTED", r);
		if (r != 0 && dbma == "auto" && !p.enteredDBMa && p.mode() != "DBMa") {
			EnterDBMa(p, GetUnlockKey(), /*allowGaid=*/false);
			if (p.mode() == "DBMa") {
				printf("Sending in %s mode... ", p.mode().c_str());
				r = SendVDM(p, sop, vdos);
				printf("-> %s (%d)\n", r == 0 ? "accepted by controller" : "REJECTED", r);
			}
		}
		if (r != 0)
			break;
		usleep(200000);
	}

	sleep(2);
	printf("--- after (2 s) ---\n");
	try {
		p.dump();
	} catch (failure &e) {
		printf("  (%s)\n", e.what());
	}
	QueryXrealUsbMaxInterfaces(/*print=*/true);
	return r ? 1 : 0;
}

int
main(int argc, char **argv)
{
	try {
		return main2(argc, argv);
	} catch (failure &e) {
		printf("%s\n", e.what());
		return 255;
	}
}
