/*
 * MiniAppleMSG: a stand-in for AppleMSGKext, the Vision Pro's sync generator (MSG): the clock that the
 * cameras, the displays and the perception pipeline take their frames from.
 *
 * Why it exists. With the Vision Pro's identity (MobileGestalt product type RealityDevice14,1),
 * -[PLSSettings doesProductTypeSupportMSG] answers YES, so polarisd's PSOrchestrator creates an MSG
 * reader (ps_msg_rt_reader_create) and AppleMSG's MSGController constructor opens the driver; with none
 * here it throws "Failed to Instantiate MSGController", polarisd aborts at every launch, and backboardd,
 * whose passthrough waits for polarisd, stops before its compositor comes up. (Under the iPhone's
 * identity polarisd never asks.)
 *
 * What AppleMSG asks for (read from AppleMSG.framework in visionOS 27.2.1's shared cache):
 *   - IOServiceMatching("AppleMSGKext"); among the matches it reads the registry properties
 *     "device-name" (a string as data) and "default-device" (one byte; MSGController(false, ...) wants
 *     the default one), then IOServiceOpen type 0;
 *   - every call is IOConnectCallStructMethod (MSGController::sendCommand):
 *       16  msgBlockIsReady    in 8 (a timeout in ns), out 0x20: byte 0 is "ready"; the reader polls it
 *        8  syncGetConfig      in 0x70 (+4 sync id, +8 config type, +0xc byte), out 0xb0: the config
 *                              (sync_config_t, 0x40 bytes) is at +8; its byte 0 says the sync runs and
 *                              its +0x30 is the frame period in 24 MHz global-time-base ticks
 *       31  map timing info    in 4 (sync id), out { u64 address, u32 size }: a ring buffer the kernel
 *                              maps into the caller (RingBufferW1Reader: a 16-byte header whose u16 at +8
 *                              is the record size, which must fit in what follows)
 *     the rest are answered with zeros and logged once each, so the next thing asked shows in the log.
 *
 * Nothing behind it ticks yet: the ring stays empty, so a reader sees a sync that runs and no frames.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"

enum {
	kMSGSyncGetConfig   = 8,
	kMSGBlockIsReady    = 16,
	kMSGMapTimingInfo   = 31,
};

/* 90 Hz in the 24 MHz global time base AppleMSG counts in (the reader sleeps period/24 microseconds) */
#define MSG_FRAME_PERIOD_TICKS  266667ull
#define MSG_RING_SIZE           (16 * 1024)
#define MSG_RING_RECORD         64u
#define MSG_RINGS               4               /* timing-info maps one client may hold */

static uint32_t gMSGSeen[64];
static unsigned gMSGSeenCount;

static bool
msgFirstTime(uint32_t selector)
{
	for (unsigned i = 0; i < gMSGSeenCount; i++) {
		if (gMSGSeen[i] == selector) {
			return false;
		}
	}
	if (gMSGSeenCount < sizeof(gMSGSeen) / sizeof(gMSGSeen[0])) {
		gMSGSeen[gMSGSeenCount++] = selector;
	}
	return true;
}

/* The class name is what AppleMSG matches on. */
class AppleMSGKext : public IOService
{
	OSDeclareDefaultStructors(AppleMSGKext);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMSGKext, IOService);

bool
AppleMSGKext::start(IOService * provider)
{
	static const char name[] = "msg0";
	static const uint8_t is_default = 1;

	if (!IOService::start(provider)) {
		return false;
	}
	OSData * data = OSData::withBytes(name, sizeof(name));
	if (data != NULL) {
		setProperty("device-name", data);
		data->release();
	}
	data = OSData::withBytes(&is_default, sizeof(is_default));
	if (data != NULL) {
		setProperty("default-device", data);
		data->release();
	}
	setProperty(kIOUserClientClassKey, "AppleMSGUserClient");
	setName("AppleMSGKext");
	registerService();
	IOLog("MiniAppleMSG: the service is up (a 90 Hz sync that never ticks)\n");
	return true;
}

class AppleMSGUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleMSGUserClient);

	task_t fTask;
	IOMemoryMap * fMaps[MSG_RINGS];

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;

private:
	IOReturn mapTimingInfo(uint32_t sync, mach_vm_address_t * address, uint32_t * size);
};

OSDefineMetaClassAndStructors(AppleMSGUserClient, IOUserClient);

bool
AppleMSGUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	for (unsigned i = 0; i < MSG_RINGS; i++) {
		fMaps[i] = NULL;
	}
	return true;
}

IOReturn
AppleMSGUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
AppleMSGUserClient::free(void)
{
	for (unsigned i = 0; i < MSG_RINGS; i++) {
		OSSafeReleaseNULL(fMaps[i]);
	}
	IOUserClient::free();
}

/* An empty ring: the header's record size is the one field the reader checks. */
IOReturn
AppleMSGUserClient::mapTimingInfo(uint32_t sync, mach_vm_address_t * address, uint32_t * size)
{
	unsigned slot = 0;

	while (slot < MSG_RINGS && fMaps[slot] != NULL) {
		slot++;
	}
	if (slot == MSG_RINGS) {
		return kIOReturnNoResources;
	}
	IOBufferMemoryDescriptor * ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, MSG_RING_SIZE, page_size);
	if (ring == NULL) {
		return kIOReturnNoMemory;
	}
	bzero(ring->getBytesNoCopy(), MSG_RING_SIZE);
	*(uint16_t *) ((uint8_t *) ring->getBytesNoCopy() + 8) = MSG_RING_RECORD;
	IOMemoryMap * map = ring->createMappingInTask(fTask, 0, kIOMapAnywhere);
	ring->release();
	if (map == NULL) {
		return kIOReturnVMError;
	}
	fMaps[slot] = map;
	*address = map->getAddress();
	*size = MSG_RING_SIZE;
	IOLog("MiniAppleMSG: timing info of sync %#x mapped at %#llx\n", sync, (unsigned long long) *address);
	return kIOReturnSuccess;
}

IOReturn
AppleMSGUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint8_t * in = (const uint8_t *) args->structureInput;
	uint32_t in_size = args->structureInput != NULL ? args->structureInputSize : 0;
	uint8_t * out = (uint8_t *) args->structureOutput;
	uint32_t out_size = out != NULL ? args->structureOutputSize : 0;
	IOReturn ret = kIOReturnSuccess;

	if (msgFirstTime(selector)) {
		char procname[33] = "", head[49] = "";
		uint32_t shown = in_size < 24 ? in_size : 24;

		for (uint32_t i = 0; i < shown; i++) {
			snprintf(head + 2 * i, sizeof(head) - 2 * i, "%02x", in[i]);
		}
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleMSG: %s[%d] selector %u (structure %u in [%s], %u out; scalars %u in, %u out)%s\n",
		    procname, proc_selfpid(), selector, in_size, head, out_size, args->scalarInputCount,
		    args->scalarOutputCount, args->structureOutputDescriptor != NULL ? " (out by descriptor)" : "");
	}
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	if (out != NULL) {
		bzero(out, out_size);
	}

	switch (selector) {
	case kMSGBlockIsReady:
		if (out_size >= 1) {
			out[0] = 1;
		}
		break;
	case kMSGSyncGetConfig:
		if (out_size >= 8 + 0x40) {
			uint64_t period = MSG_FRAME_PERIOD_TICKS;

			out[8] = 1;
			memcpy(out + 8 + 0x30, &period, sizeof(period));
		}
		break;
	case kMSGMapTimingInfo: {
		mach_vm_address_t address = 0;
		uint32_t size = 0, sync = 0;

		if (in_size >= 4) {
			memcpy(&sync, in, sizeof(sync));
		}
		if (out_size < 12) {
			return kIOReturnBadArgument;
		}
		ret = mapTimingInfo(sync, &address, &size);
		if (ret == kIOReturnSuccess) {
			uint64_t a = address;

			memcpy(out, &a, sizeof(a));
			memcpy(out + 8, &size, sizeof(size));
		}
		break;
	}
	default:
		break;
	}
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * desc = args->structureOutputDescriptor;

		if (desc->prepare() == kIOReturnSuccess) {
			uint8_t zero = 0;

			for (uint64_t at = 0; at < desc->getLength(); at++) {
				desc->writeBytes(at, &zero, 1);
			}
			desc->complete();
			args->structureOutputDescriptorSize = (uint32_t) desc->getLength();
		}
	}
	return ret;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleMSGStart(void)
{
	IOService * resources = IOService::getResourceService();
	AppleMSGKext * msg = OSTypeAlloc(AppleMSGKext);

	if (resources == NULL || msg == NULL || !msg->init() || !msg->attach(resources)) {
		OSSafeReleaseNULL(msg);
		IOLog("MiniAppleMSG: cannot create the service\n");
		return;
	}
	if (!msg->start(resources)) {
		msg->detach(resources);
	}
	msg->release();
}
