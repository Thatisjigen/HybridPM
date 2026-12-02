//  HybridPM for the Acer Nitro ANV15-52 (i9-13900H) - ATTRIBUTION NOTICE: this file is a MODIFIED copy of XE-PM,
//  src/NootedGreen/kern_xepm.cpp in https://github.com/JulioNectar/Hackintosh-XPS13Plus-IrisXe-Tahoe at commit
//  99631db20ad841bb5d5f3934e4ffa4dc09f92dee (NootedGreen fork by JulioNectar; NootedGreen by StezzaPilot), licensed
//  under the Thou Shalt Not Profit License 1.0 (LICENSE-TSNPL-1.0.txt beside this file); this file is under the same
//  license. Changes: taken out of NootedGreen into a standalone
//  Lilu plugin; boot-args and sysctls renamed (-hpm, hpmepp, hpmcst, hpmd3, hpmpl1; debug.hybridpm); the D3hot step
//  can be turned off (hpmd3=0); log prefix HybridPM. The logic of the six steps is unchanged.
//  Victus fork (TrDiTu/HybridPM, branch victus): adds XE-HWPAUTO from the Victus NootedGreen patch v8 - HWP desired = 0
//  (autonomous clock), on by default here; hpmauto=0 or sysctl debug.hybridpm.hwpauto=0 turns it off.
//  Step 1 on hybrid cores: P-cores convert a lower max from XCPM (Low Power Mode) instead of raising it to the highest,
//  and E-cores keep XCPM's request.
//
//  XE-PM: CPU performance and idle power profile for hybrid Alder Lake / Raptor Lake (and Tiger Lake) under XCPM.
//  On by default; -nohpm leaves XCPM alone (hpm=W also sets PL1 = W watts). Everything is applied 20 s after the patcher loads (system up), re-checked at 60 s.
//
//  1. HWP units (hybrid P-cores). XCPM writes IA32_HWP_REQUEST (0x774) max/desired in 100 MHz ratio units (max = the
//     TURBO_RATIO_LIMIT value, 50 on an i7-1360P). On hybrid P-cores one HWP performance unit is ~78.7 MHz (Linux
//     intel_pstate hybrid scaling factor 78741; HWP_CAPABILITIES highest = 64 for 5.0 GHz), so max 50 caps them at
//     ~3.9 GHz. The static XCPM routine at _xcpm_enable_pstate_ctrs+0x1190 (macOS 26.7.1 25G241) takes the target
//     multiplier and writes the local CPU's request; it is routed, and after Apple's write the request is rescaled.
//     On a hybrid P-core (CPUID 0x1A core type 0x40) max and desired both scale by highest / turbo, where turbo is
//     the 1-core ratio of TURBO_RATIO_LIMIT (0x1AD bits 7:0), the 100 MHz ratio that reaches the highest perf. XCPM's
//     full max becomes the highest; a lower max it asks for (Low Power Mode, thermal) stays proportionally lower.
//     E-cores already count 100 MHz units and keep XCPM's request. Non-hybrid cores whose highest perf exceeds the
//     requested max keep the original rule (max -> highest, desired -> desired * highest / max). The route is
//     installed only after the prologue and the write site match byte for byte.
//  2. EPP. XCPM's frequency vector asks EPP 0x80. On ADL/RPL mobile parts that clips one-core turbo (Intel, Linux 5.17
//     intel_pstate: EPP <= 102 needed). The profile writes EPP 64 (hpmepp=N to choose, sysctl debug.hybridpm.epp): with
//     HWP choosing the clock, at 96 a core rose too slowly for the short, periodic work of composing a 144 Hz display and
//     frames were dropped; 64 is the highest value that kept the displays smooth, with the lowest idle draw of 0 to 96.
//  3. Energy-efficient turbo off (MSR_POWER_CTL 0x1FC bit 19).
//  4. XCPM idle table (_xcpm_cstate_table): for the spoofed CPU it has C8 (0x40) and C10 (0x60) disabled and C3 (0x10,
//     not an ADL/RPL/TGL state) enabled, so cores stop at C6 or fall back to C1. C8/C10 are enabled and C3 disabled,
//     only if the three entries carry exactly those hints.
//  5. D3hot for PCI functions macOS has no driver for (IPU camera, GNA, ISH, DPTF participant, Thunderbolt/USB4 DMA),
//     by device id, only when nothing is attached (or only a client that never matched).
//  6. Optional sustained power limit: hpm=W (profile + PL1) or hpmpl1=W writes PL1 in the MCHBAR RAPL register (0x59A0; the MSR 0x610 PL1
//     is already higher on these machines and the lower of the two applies). Left alone without the boot-arg. On the
//     XPS 13 Plus, 22 W gave +23 % on a 45 s all-core load at ~85 C; 25 W and 28 W reached 93-94 C and ran slower.
//  Measured on a Dell XPS 13 Plus 9320 (i7-1360P): Geekbench 7 single-core 1269 -> 1697, multi-core 5859 -> 6148,
//  one-thread clock 3.3 -> 4.3-4.85 GHz, idle package ~4.6 -> ~3.3 W.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/proc.h>
#include <sys/sysctl.h>

extern "C" void mp_rendezvous_no_intrs(void (*fn)(void *), void *arg);
extern "C" int cpu_number(void);

static inline uint64_t xpRdmsr(uint32_t m) { uint32_t lo, hi; asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return ((uint64_t)hi << 32) | lo; }
static inline void xpWrmsr(uint32_t m, uint64_t v) { asm volatile("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }

static bool gXpOn = false;
static int gXpHwp = 0, gXpEpp = -1;                 // sysctl debug.hybridpm.hwp / .epp (root)
// XE-HWPAUTO (Victus patch v8): 1 = clear the HWP desired-performance field so the core picks its own clock (autonomous
// HWP, like Linux intel_pstate). XCPM writes a low "desired" on a core it just moved a thread to and raises it only on
// its next control tick; with XNU moving a single thread across 2-16 P-cores per second the clock kept dropping.
// On the i7-12650H (NootedGreen XE-PM) GB7 went 1191/5637 -> 2030/9646. sysctl debug.hybridpm.hwpauto (live, root)
// or boot-arg hpmauto=0|1; default 1 in this fork.
static int gXpAuto = 1;
static int gXpEet = 0, gXpCst = 0, gXpD3 = 0, gXpRoute = 0;   // status
static bool gXpD3Want = true;   // D3hot for driverless PCI devices; hpmd3=0 turns it off
static mach_vm_address_t gXpOrgSetMult = 0, gXpCstPtr = 0;
static bool gXpCstWant = true;   // hpmcst=0 keeps XCPM's idle table (coil whine from deep C-state transitions)

// ─── 1/2: XCPM HWP request ───────────────────────────────────────────────────────────────────────────────────────
// Core type of the CPU this runs on: CPUID 0x1A EAX[31:24], 0x40 P-core, 0x20 E-core; 0 without hybrid (CPUID 7 EDX[15]).
static inline uint32_t xpCoreType() {
	uint32_t a, b, c, d;
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
	if (!(d & (1U << 15))) return 0;
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x1A), "c"(0));
	return a >> 24;
}

// Max and desired of an HWP request (0x774 or 0x772) as XCPM wrote them, in 100 MHz ratios, converted to this core's
// HWP units (see step 1). Without a usable turbo ratio a P-core falls back to the original rule.
static uint64_t xpRescaleAs(uint64_t v, uint32_t hi, uint32_t type, uint32_t turbo) {
	const uint32_t max = (uint32_t)(v >> 8) & 0xff, des = (uint32_t)(v >> 16) & 0xff;
	if (!max || hi >= 0xff || type == 0x20) return v;
	uint32_t ref = hi > max ? max : 0;
	if (type == 0x40 && turbo && turbo < hi) ref = turbo;
	if (!ref) return v;
	uint32_t m = (max * hi + ref / 2) / ref, d = des ? (des * hi + ref / 2) / ref : 0;
	if (m > hi) m = hi;
	if (d > m) d = m;
	return (v & ~0xFFFF00ULL) | ((uint64_t)m << 8) | ((uint64_t)d << 16);
}

// P-core reference for the package request: highest perf (0x771) and 1-core turbo ratio (0x1AD), recorded the first
// time this runs on a P-core. Under package control every core follows 0x772, so its max must be converted to P-core
// units whichever core XCPM happens to write it from; an E-core alone would leave the P-cores capped (~3.9 GHz).
static volatile uint32_t gXpPHi = 0, gXpPTurbo = 0;

static uint64_t xpRescale(uint64_t v, uint32_t hi) {
	const uint32_t type = xpCoreType();
	const uint32_t turbo = type == 0x40 ? (uint32_t)(xpRdmsr(0x1AD) & 0xff) : 0;
	if (type == 0x40 && !gXpPHi && hi && hi < 0xff) { gXpPTurbo = turbo; gXpPHi = hi; }
	return xpRescaleAs(v, hi, type, turbo);
}

static uint64_t xpRescalePkg(uint64_t v, uint32_t hi) {
	const uint32_t phi = gXpPHi, pturbo = gXpPTurbo;
	if (xpCoreType() == 0x20 && phi) return xpRescaleAs(v, phi, 0x40, pturbo);
	return xpRescale(v, hi);
}

static uint64_t xpSetMult(uint64_t mult, uint64_t a1, uint64_t a2, uint64_t a3) {   // only edi is used by Apple
	const uint64_t r = FunctionCast(xpSetMult, gXpOrgSetMult)(mult, a1, a2, a3);
	// XCPM calls this before it enables HWP; the HWP MSRs #GP until IA32_PM_ENABLE bit 0 is set.
	if (gXpHwp && (xpRdmsr(0x770) & 1)) {
		const uint64_t v = xpRdmsr(0x774);
		if (v & (1ULL << 42)) {
			// Package control: this core follows IA32_HWP_REQUEST_PKG (0x772), which XCPM
			// fills in the same 100 MHz units. Rescale it to P-core units (also when XCPM
			// writes it from an E-core, using the recorded P-core reference); E-cores clip
			// to their own limit. HWPAUTO applies here too: desired 0 lets each core pick.
			const uint64_t pv = xpRdmsr(0x772);
			uint64_t np = xpRescalePkg(pv, (uint32_t)(xpRdmsr(0x771) & 0xff));
			if (gXpAuto) np &= ~0xFF0000ULL;
			if (gXpEpp >= 0) np = (np & ~0xFF000000ULL) | ((uint64_t)gXpEpp << 24);
			if (np != pv) xpWrmsr(0x772, np);
			return r;
		}
		uint64_t nv = xpRescale(v, (uint32_t)(xpRdmsr(0x771) & 0xff));
		if (gXpAuto) nv &= ~0xFF0000ULL;   // desired = 0: autonomous selection inside [min, max], guided by EPP
		if (gXpEpp >= 0) nv = (nv & ~0xFF000000ULL) | ((uint64_t)gXpEpp << 24);
		if (nv != v) xpWrmsr(0x774, nv);
	}
	return r;
}

// ─── 3: energy-efficient turbo ───────────────────────────────────────────────────────────────────────────────────
static void xpEetOne(void *) {
	const uint64_t v = xpRdmsr(0x1FC);
	if (!(v & (1ULL << 19))) xpWrmsr(0x1FC, v | (1ULL << 19));
}

// ─── 4: XCPM idle table ──────────────────────────────────────────────────────────────────────────────────────────
// on = C8/C10 enabled, C3 disabled; !on = XCPM's own table back. Returns 1 (fix on), 0 (stock), 2-4 errors.
static int xpCstSet(bool on) {
	uint8_t *tab = gXpCstPtr ? *reinterpret_cast<uint8_t **>(gXpCstPtr) : nullptr;
	if (!tab) return 2;
	auto hint = [&](int i) { return *reinterpret_cast<volatile uint32_t *>(tab + i * 24 + 4); };
	auto en = [&](int i) { return reinterpret_cast<volatile uint32_t *>(tab + i * 24 + 8); };
	if (hint(0) != 0x60 || hint(2) != 0x40 || hint(6) != 0x10) return 3;
	const uint32_t want = on ? 1 : 0;
	if (*en(0) == want && *en(2) == want && *en(6) == !want) return on ? 1 : 0;
	if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) return 4;
	*en(0) = want; *en(2) = want; *en(6) = !want;
	MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
	return on ? 1 : 0;
}
static int xpCstFix() { return xpCstSet(gXpCstWant); }

// ─── 5: D3hot for driverless functions ───────────────────────────────────────────────────────────────────────────
static int xpD3() {
	static const uint16_t ids[] = {
		0xa75d, 0x465d, 0x9a19,           // IPU6 camera (RPL-P, ADL-P, TGL)
		0xa74f, 0x464f, 0x9a11,           // GNA
		0x51fc, 0x54fc, 0xa0fc,           // ISH (ADP-P, ADP-N, TGP-LP)
		0xa71d, 0x461d, 0x9a03,           // DPTF processor participant
		0xa73e, 0xa76d, 0x463e, 0x466d, 0x9a1b, 0x9a1d,   // Thunderbolt 4 / USB4 DMA (macOS has no host driver here)
	};
	int n = 0;
	OSIterator *it = IOService::getMatchingServices(IOService::serviceMatching("IOPCIDevice"));
	if (!it) return 0;
	while (auto *o = it->getNextObject()) {
		auto *d = OSDynamicCast(IOPCIDevice, o);
		if (!d) continue;
		if (IOService *cl = d->getClient())   // e.g. a USBToolBox instance on the TBT DMA that never matched
			if (cl->getState() & (kIOServiceMatchedState | kIOServiceRegisteredState)) continue;
		const uint32_t id = d->configRead32(0);
		if ((id & 0xffff) != 0x8086) continue;
		bool want = false;
		for (uint16_t w : ids) if (w == (id >> 16)) want = true;
		uint8_t pm = 0;
		if (!want || !d->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm) continue;
		const uint16_t cs = d->configRead16(pm + 4);
		if ((cs & 3) != 3) { d->configWrite16(pm + 4, (uint16_t)(cs | 3)); n++; }
	}
	it->release();
	return n;
}

// ─── 6: MCHBAR PL1 ───────────────────────────────────────────────────────────────────────────────────────────────
static int gXpPl1 = 0, gXpPl1Set = 0;   // requested watts, written value (1/8 W units) read back
static void xpPl1() {
	if (gXpPl1 <= 0) return;
	uint64_t mch = 0;
	OSIterator *it = IOService::getMatchingServices(IOService::serviceMatching("IOPCIDevice"));
	if (!it) return;
	while (auto *o = it->getNextObject()) {
		auto *d = OSDynamicCast(IOPCIDevice, o);
		if (d && !d->getBusNumber() && !d->getDeviceNumber() && !d->getFunctionNumber()) {
			const uint64_t v = ((uint64_t)d->configRead32(0x4C) << 32) | d->configRead32(0x48);
			if (v & 1) mch = v & 0x7FFFFE0000ULL;
			break;
		}
	}
	it->release();
	if (!mch) return;
	const uint32_t unit = (uint32_t)(xpRdmsr(0x606) & 0xF);   // power unit 1/2^n W (3 -> 1/8 W)
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(mch + 0x5000, 0x1000, kIODirectionInOut);
	if (!md) return;
	if (IOMemoryMap *mm = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache)) {
		auto *lo = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress() + 0x9A0);
		auto *hi = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress() + 0x9A4);
		if (!(*hi & 0x80000000U)) {   // lock bit 63
			const uint32_t want = (uint32_t)gXpPl1 << unit;
			if (want && want <= 0x7FFF && (*lo & 0x7FFF) != want) *lo = (*lo & ~0x7FFFU) | want | 0x8000U;   // + enable
			gXpPl1Set = (int)(*lo & 0x7FFF);
		} else gXpPl1Set = -1;
		mm->release();
	}
	md->release();
}

static void xpApply(thread_call_param_t, thread_call_param_t) {
	xpPl1();
	gXpCst = xpCstFix();
	if (gXpD3Want) gXpD3 += xpD3();
	if (!gXpEet) { mp_rendezvous_no_intrs(xpEetOne, nullptr); gXpEet = (int)((xpRdmsr(0x1FC) >> 19) & 1); }
	if (gXpOrgSetMult) gXpHwp = 1;   // takes effect at XCPM's next request on each CPU
	IOLog("HybridPM: profile on: HWP rescale %d (route %d), EPP %d, EE turbo off %d, C8/C10 %d, D3 %d, PL1 %d W (0x%x), HWPAUTO %d\n",
	      gXpHwp, gXpRoute, gXpEpp, gXpEet, gXpCst, gXpD3, gXpPl1, gXpPl1Set, gXpAuto);
}

// ─── sensors (always registered, read only): debug.hybridpm.sensors ──────────────────────────────────────────────────
// The stack has no working CPU temperature source (SMCProcessor finds no instances), so the menu-bar tool reads this:
// struct { u32 version 1, ncpu, tjmax, pkg_temp_c; u8 core_temp_c[32]; u8 core_type[32] (0x40 P, 0x20 E);
//          u32 energy_unit_bits; u32 pad; u64 pkg_energy (0x611), ia_energy (0x639), gt_energy (0x641) }.
// Temperatures are TjMax minus the digital readout of IA32_THERM_STATUS / IA32_PACKAGE_THERM_STATUS.
struct XpSensors { uint32_t ver, ncpu, tjmax, pkg; uint8_t core[32], type[32]; uint32_t eunit, pad; uint64_t epkg, eia, egt; };
static XpSensors gXpSens;
static void xpSensOne(void *) {
	const int c = cpu_number();
	if (c < 0 || c >= 32) return;
	const uint32_t tj = (uint32_t)(xpRdmsr(0x1A2) >> 16) & 0xff, dro = (uint32_t)(xpRdmsr(0x19C) >> 16) & 0x7f;
	gXpSens.core[c] = (uint8_t)(tj > dro ? tj - dro : 0);
	uint32_t r[4];
	asm volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(0x1A), "c"(0));
	gXpSens.type[c] = (uint8_t)(r[0] >> 24);
	__sync_fetch_and_add(&gXpSens.ncpu, 1);
}
// The sample runs a cross-CPU rendezvous and reads the RAPL energy MSRs, so its
// result is cached: a reader gets at most one refresh every 500 ms. That bounds
// the cost (otherwise every read halts all CPUs) and the time resolution of the
// RAPL energy counters, which at a high sampling rate are a power side channel.
static uint64_t gXpSensAtNs = 0;
static void xpSensRefresh() {
	bzero(&gXpSens, sizeof(gXpSens));
	gXpSens.ver = 1;
	mp_rendezvous_no_intrs(xpSensOne, nullptr);
	gXpSens.tjmax = (uint32_t)(xpRdmsr(0x1A2) >> 16) & 0xff;
	const uint32_t pd = (uint32_t)(xpRdmsr(0x1B1) >> 16) & 0x7f;
	gXpSens.pkg = gXpSens.tjmax > pd ? gXpSens.tjmax - pd : 0;
	gXpSens.eunit = (uint32_t)(xpRdmsr(0x606) >> 8) & 0x1f;
	gXpSens.epkg = xpRdmsr(0x611) & 0xffffffffULL;
	gXpSens.eia = xpRdmsr(0x639) & 0xffffffffULL;
	gXpSens.egt = xpRdmsr(0x641) & 0xffffffffULL;
}
static int xpSensors SYSCTL_HANDLER_ARGS {
	// Root only: an unprivileged process must not be able to read per-core
	// temperature and RAPL energy (a power side channel), nor trigger the
	// all-CPU rendezvous the refresh performs.
	if (proc_suser(req->p) != 0)
		return EPERM;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	if (gXpSensAtNs == 0 || ns - gXpSensAtNs >= 500000000ULL) {
		xpSensRefresh();
		gXpSensAtNs = ns;
	}
	return SYSCTL_OUT(req, &gXpSens, sizeof(gXpSens));
}

SYSCTL_NODE(_debug, OID_AUTO, hybridpm, CTLFLAG_RW, 0, "HybridPM (XE-PM)");
SYSCTL_PROC(_debug_hybridpm, OID_AUTO, sensors, CTLTYPE_OPAQUE | CTLFLAG_RD, nullptr, 0, xpSensors, "S", "temperatures and RAPL energy");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, hwp, CTLFLAG_RW, &gXpHwp, 0, "HWP rescale on hybrid P-cores");
static int xpEppCtl SYSCTL_HANDLER_ARGS {   // sudo sysctl -w debug.hybridpm.epp=N (live): -1 = XCPM's, else 0..255
	int v = gXpEpp;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	// The value is shifted into bits 24-31 of IA32_HWP_REQUEST (0x774): anything outside -1..255 would set
	// reserved bits and the wrmsr would #GP, i.e. panic. The hpmepp boot argument is already clamped the same way.
	if (v < -1 || v > 255) return EINVAL;
	gXpEpp = v;
	return 0;
}
SYSCTL_PROC(_debug_hybridpm, OID_AUTO, epp, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpEppCtl, "I", "EPP override: -1 = XCPM's, else 0..255 (write root)");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, hwpauto, CTLFLAG_RW, &gXpAuto, 0, "1 = HWP desired 0 (autonomous clock)");
SYSCTL_UINT(_debug_hybridpm, OID_AUTO, pcore_hi, CTLFLAG_RD, (unsigned int *)&gXpPHi, 0, "P-core HWP highest used for the package request (0 = not yet seen)");
SYSCTL_UINT(_debug_hybridpm, OID_AUTO, pcore_turbo, CTLFLAG_RD, (unsigned int *)&gXpPTurbo, 0, "P-core 1-core turbo ratio used for the package request");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, eet_off, CTLFLAG_RD, &gXpEet, 0, "");
static int xpCstCtl SYSCTL_HANDLER_ARGS {   // sudo sysctl -w debug.hybridpm.cst=0|1 (live)
	int v = gXpCst;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	gXpCstWant = v != 0;
	gXpCst = xpCstSet(gXpCstWant);
	return gXpCst >= 2 ? EIO : 0;
}
SYSCTL_PROC(_debug_hybridpm, OID_AUTO, cst, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpCstCtl, "I", "1 = C8/C10 on (write 0/1, root)");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, d3, CTLFLAG_RD, &gXpD3, 0, "");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, route, CTLFLAG_RD, &gXpRoute, 0, "1 = HWP route installed");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, pl1_w, CTLFLAG_RD, &gXpPl1, 0, "requested PL1 (hpmpl1)");
SYSCTL_INT(_debug_hybridpm, OID_AUTO, pl1_set, CTLFLAG_RD, &gXpPl1Set, 0, "MCHBAR PL1 field after the write, -1 = locked");

void hpmInstall(KernelPatcher &patcher) {
	int pmw = 0;   // hpm=W: PL1 = W watts as well (the profile itself is on unless -nohpm)
	const bool pmVal = PE_parse_boot_argn("hpm", &pmw, sizeof(pmw));
	sysctl_register_oid(&sysctl__debug_hybridpm);           // the sensors are always there (menu-bar temperature tool)
	sysctl_register_oid(&sysctl__debug_hybridpm_sensors);
	if (checkKernelArgument("-nohpm")) return;
	gXpOn = true;
	int e = 0;
	gXpEpp = (PE_parse_boot_argn("hpmepp", &e, sizeof(e)) && e >= 0 && e <= 255) ? e : 64;
	int au = 1;
	if (PE_parse_boot_argn("hpmauto", &au, sizeof(au))) gXpAuto = au != 0;
	int cw = 1;
	if (PE_parse_boot_argn("hpmcst", &cw, sizeof(cw))) gXpCstWant = cw != 0;
	int d3 = 1;
	if (PE_parse_boot_argn("hpmd3", &d3, sizeof(d3))) gXpD3Want = d3 != 0;
	int w = 0;
	if (PE_parse_boot_argn("hpmpl1", &w, sizeof(w)) && w >= 5 && w <= 64) gXpPl1 = w;
	else if (pmVal && pmw >= 5 && pmw <= 64) gXpPl1 = pmw;
	gXpCstPtr = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_cstate_table");
	patcher.clearError();
	const mach_vm_address_t base = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_enable_pstate_ctrs");
	patcher.clearError();
	if (base) {
		const mach_vm_address_t fn = base + 0x1190;
		static const uint8_t pro[] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x89, 0xFB};   // push rbp; mov rbp,rsp; push rbx; push rax; mov ebx,edi
		static const uint8_t wr[] = {0x89, 0xF8, 0xC1, 0xEA, 0x18, 0xB9, 0x74, 0x07, 0x00, 0x00, 0x0F, 0x30};   // +0x168: ...; mov ecx,0x774; wrmsr
		auto *p = reinterpret_cast<const uint8_t *>(fn);
		bool ok = true;
		for (size_t i = 0; i < sizeof(pro); i++) if (p[i] != pro[i]) ok = false;
		for (size_t i = 0; i < sizeof(wr); i++) if (p[0x168 + i] != wr[i]) ok = false;
		if (ok) {
			gXpOrgSetMult = patcher.routeFunction(fn, reinterpret_cast<mach_vm_address_t>(xpSetMult), true);
			if (patcher.getError() != KernelPatcher::Error::NoError) { gXpOrgSetMult = 0; patcher.clearError(); }
		}
		gXpRoute = gXpOrgSetMult ? 1 : (ok ? 5 : 3);
	} else gXpRoute = 2;
	sysctl_register_oid(&sysctl__debug_hybridpm_hwp);
	sysctl_register_oid(&sysctl__debug_hybridpm_epp);
	sysctl_register_oid(&sysctl__debug_hybridpm_hwpauto);
	sysctl_register_oid(&sysctl__debug_hybridpm_pcore_hi);
	sysctl_register_oid(&sysctl__debug_hybridpm_pcore_turbo);
	sysctl_register_oid(&sysctl__debug_hybridpm_eet_off);
	sysctl_register_oid(&sysctl__debug_hybridpm_cst);
	sysctl_register_oid(&sysctl__debug_hybridpm_d3);
	sysctl_register_oid(&sysctl__debug_hybridpm_route);
	sysctl_register_oid(&sysctl__debug_hybridpm_pl1_w);
	sysctl_register_oid(&sysctl__debug_hybridpm_pl1_set);
	uint64_t dl;
	thread_call_t t20 = thread_call_allocate(xpApply, nullptr), t60 = thread_call_allocate(xpApply, nullptr);
	clock_interval_to_deadline(20, kSecondScale, &dl);
	if (t20) thread_call_enter_delayed(t20, dl);
	clock_interval_to_deadline(60, kSecondScale, &dl);
	if (t60) thread_call_enter_delayed(t60, dl);
	IOLog("HybridPM: HWP route %d, idle table %s, D3 %s, EPP %d; profile in 20 s\n", gXpRoute, gXpCstPtr ? "found" : "missing", gXpD3Want ? "on" : "off", gXpEpp);
}
