/* SPDX-License-Identifier: BSD-2-Clause
 * Minimal non-Apple device-tree platform for the Exynos 9820 first boot.
 */
#include <pexpert/arm64/board_config.h>
#if defined(B2L)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <uuid/uuid.h>
#include "b2l_platform_uuid.h"
#include <arm64/b2l_diag.h>
#include "b2l_card_args.h"

class B2LPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(B2LPlatformExpert);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
	void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) APPLE_KEXT_OVERRIDE;
	void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(B2LPlatformExpert, IODTPlatformExpert);

/* UTC seconds at loader handoff, from the PMIC RTC.  The kernel has no RTC
 * driver, so the calendar is boot epoch plus time since boot.  Static so the
 * values are zero before start() runs. */
static clock_sec_t gB2LBootEpoch;
static bool gB2LHaveBootEpoch;

/*
 * configd's InterfaceNamer reports nothing until it has opened this service, or
 * until its timeout passes, and everything that lists network interfaces waits for
 * that report: Settings froze behind it. The real class lives in IONetworkingFamily,
 * which this kernel does not have. configd only uses the connection to register
 * interfaces, and this port has none, so the user client has no methods.
 */
class IONetworkStack : public IOService {
	OSDeclareDefaultStructors(IONetworkStack);
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

class IONetworkStackUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IONetworkStackUserClient);
public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

IOReturn
IONetworkStackUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

extern "C" void b2l_power_init(void);
extern "C" void b2l_usb_start(void);
extern "C" void b2l_wifi_start(void);
extern "C" void b2l_perf_start(void);
extern "C" bool b2l_power_halt_restart(unsigned int type);

int
B2LPlatformExpert::haltRestart(unsigned int type)
{
	return b2l_power_halt_restart(type) ? 0 : IODTPlatformExpert::haltRestart(type);
}

void
B2LPlatformExpert::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	clock_sec_t sys = 0;
	clock_nsec_t ns = 0;

	clock_get_system_nanotime(&sys, &ns);
	if (!gB2LHaveBootEpoch) {
		/* No loader RTC value: keep the previous epoch-zero behaviour. */
		*secs = 0;
		*nsecs = 0;
		return;
	}
	*secs = gB2LBootEpoch + sys;
	*nsecs = ns;
}

void
B2LPlatformExpert::setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs)
{
	clock_sec_t sys = 0;
	clock_nsec_t ns = 0;

	(void)nsecs;
	clock_get_system_nanotime(&sys, &ns);
	/* Rebase the boot epoch so later reads report the time userspace just
	 * set (NTP or Settings), without writing the PMIC from the kernel. */
	gB2LBootEpoch = secs - sys;
	gB2LHaveBootEpoch = true;
}

/* What the loader did with the SD card's b2largs partition (b2l_card_args.h).
 * The loader's own messages are on the screen only; this one is in the log. */
static void
b2l_card_args_report(void)
{
	const char *text = NULL;
	unsigned length = 0;
	int status = b2l_card_args_find(PE_boot_args(), &text, &length);

	if (status < 0) {
		b2l_diag_record("B2L ARGS: no card arguments (no SD card handed over, or a loader without them)\n");
	} else if (status == B2L_CARD_ARGS_APPLIED) {
		b2l_diag_record("B2L ARGS: card arguments applied: %.*s\n", (int)length, text);
	} else {
		b2l_diag_record("B2L ARGS: card arguments: %s (status %d)\n", b2l_card_args_status_text(status), status);
	}
}

bool
B2LPlatformExpert::start(IOService *provider)
{
	b2l_card_args_report();
	b2l_power_init();
	b2l_usb_start();
	b2l_wifi_start();
	b2l_perf_start();
	IOLog("B2L: starting device-tree platform expert\n");
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    OSData *wifi=chosen?OSDynamicCast(OSData,chosen->getProperty("mac-address-wifi0")):nullptr;
    bool wifiPresent=wifi&&wifi->getLength()==6;
    IOLog("B2L: WiFi MAC metadata %s (address redacted)\n",wifiPresent?"present, 6 bytes":"absent");
    OSData *bootTime=chosen?OSDynamicCast(OSData,chosen->getProperty("b2l,boot-time")):nullptr;
    if(bootTime&&bootTime->getLength()==sizeof(uint64_t)){
        uint64_t epoch=0;
        memcpy(&epoch,bootTime->getBytesNoCopy(),sizeof(epoch));
        if(epoch>=1600000000ULL&&epoch<4102444800ULL){
            gB2LBootEpoch=(clock_sec_t)epoch;
            gB2LHaveBootEpoch=true;
            IOLog("B2L: calendar boot epoch %lu from the loader PMIC RTC\n",(unsigned long)epoch);
        }else{
            IOLog("B2L: loader boot time %lu is outside 2020..2099; calendar starts at zero\n",(unsigned long)epoch);
        }
    }else{
        IOLog("B2L: no loader boot time; calendar starts at zero\n");
    }
    if(provider->getProperty(kIOPlatformUUIDKey)==nullptr){
        uint8_t uuid[16];
        uuid_string_t text;
        b2l_platform_uuid(wifiPresent?wifi->getBytesNoCopy():nullptr,wifiPresent?wifi->getLength():0,uuid);
        uuid_unparse(uuid,text);
        OSString *string=OSString::withCString(text);
        provider->setProperty(kIOPlatformUUIDKey,string);
        publishResource(kIOPlatformUUIDKey,string);
        OSSafeReleaseNULL(string);
        IOLog("B2L: IOPlatformUUID published, %s\n",wifiPresent?"unit-specific":"constant");
    }
    if(chosen)chosen->release();
    uint32_t sleepDisabled=0;
    if(PE_get_default("sleep-disabled",&sleepDisabled,sizeof(sleepDisabled)) && sleepDisabled)
        IOLog("B2L PM: system sleep disabled until CPU suspend/resume support is available\n");
	registerService();
	IONetworkStack *stack = OSTypeAlloc(IONetworkStack);
	if (stack != nullptr && stack->init() && stack->attach(this)) {
		stack->setProperty(kIOUserClientClassKey, "IONetworkStackUserClient");
		stack->registerService();
	}
	OSSafeReleaseNULL(stack);
	IOLog("B2L: platform expert registered; software product iPhone17,2, Samsung B2L hardware\n");
	return true;
}

const char *B2LPlatformExpert::deleteList(void) { return "()"; }
const char *B2LPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
B2LPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/* There is no Apple NVRAM /options service.  Publish the real boot CPU
	 * without fabricating a firmware NVRAM device. */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != nullptr) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, nullptr));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));
    IORegistryEntry *armio=root->childFromPath("arm-io",gIODTPlane);
    if(armio){createNubs(this,IODTFindMatchingEntries(armio,kIODTExclusive,"('gic')"));armio->release();}

}
#endif
