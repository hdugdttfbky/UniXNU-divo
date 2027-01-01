/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * iOS 16 IOAcceleratorES-compatible registry service for the Adreno 750v2
 * Metal plugin (NativeAdrenoMetal.bundle). The iOS 16 _MTLRegisterDevices
 * discovery chain matches IOServiceMatching("IOAcceleratorES"), reads
 * MetalPluginName / MetalPluginClassName and loads
 * /System/Library/Extensions/<MetalPluginName>.bundle.
 *
 * The user client implements the byte-exact NativeAdreno KMD ABI v2
 * (open type 0x4147, selectors 1..18) and forwards every method to the
 * hardware-backed DivoGPU ops registered by divo_gpu_kmd_register().
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "divo_gpu_publish.h"

/* The service class must be named IOAcceleratorES: IOServiceMatching() from
 * backboardd and snapmetal-probe builds {"IOProviderClass"="IOAcceleratorES"}
 * which matches the IOKit metaclass name, not setName() or a log string.
 * A previous DivoAcceleratorES class registered successfully but was invisible
 * to IOServiceGetMatchingService("IOAcceleratorES") (opens=0, refusals=0). */
class IOAcceleratorES : public IOService {
    OSDeclareDefaultStructors(IOAcceleratorES)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
        OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService)

/* IOUserClient declares private/abstract structors; instantiate a minimal
 * concrete subclass implementing the KMD ABI v2 external method surface. */
class DivoAcceleratorClient : public IOUserClient {
    OSDeclareDefaultStructors(DivoAcceleratorClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
        OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
        IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(UInt32 selector, IOExternalMethodArguments *args,
        IOExternalMethodDispatch *dispatch = NULL,
        OSObject *target = NULL, void *reference = NULL) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
private:
    task_t fOwningTask;
};

OSDefineMetaClassAndStructors(DivoAcceleratorClient, IOUserClient)

static volatile uint32_t divoAccelOpens, divoAccelRefusals;
static volatile uint32_t divoAccelLastType;
static const struct divo_gpu_kmd_ops *divoKmdOps = NULL;
static void *divoKmdCookie = NULL;

/* Exact wire sizes of the 18 NativeAdreno KMD ABI v2 selectors. */
static const uint32_t divoKmdInSize[DIVO_KMD_SELECTOR_COUNT] = {
    0, 0, sizeof(struct divo_kmd_bo_alloc), sizeof(struct divo_kmd_bo_map),
    sizeof(struct divo_kmd_bo_free), sizeof(struct divo_kmd_submit),
    sizeof(struct divo_kmd_wait_fence), 0, 0,
    sizeof(struct divo_kmd_metadata), sizeof(struct divo_kmd_metadata),
    sizeof(struct divo_kmd_queue), sizeof(struct divo_kmd_queue),
    sizeof(struct divo_kmd_bo_cpu_map), sizeof(struct divo_kmd_bo_cpu_unmap),
    0, sizeof(struct divo_kmd_bo_import), sizeof(struct divo_kmd_priority),
    sizeof(struct divo_kmd_note)
};
static const uint32_t divoKmdOutSize[DIVO_KMD_SELECTOR_COUNT] = {
    0, sizeof(struct divo_kmd_params), sizeof(struct divo_kmd_bo_alloc_reply),
    sizeof(struct divo_kmd_bo_map_reply), 0, sizeof(struct divo_kmd_submit_reply),
    0, sizeof(struct divo_kmd_timestamp), sizeof(struct divo_kmd_status),
    0, sizeof(struct divo_kmd_metadata), sizeof(struct divo_kmd_queue_reply),
    0, sizeof(struct divo_kmd_bo_cpu_map_reply), 0,
    sizeof(struct divo_kmd_device_info), sizeof(struct divo_kmd_bo_alloc_reply),
    0, 0
};

bool DivoAcceleratorClient::initWithTask(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties)
{
    fOwningTask = NULL;
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fOwningTask = owningTask;
    return true;
}

void DivoAcceleratorClient::free()
{
    fOwningTask = NULL;
    IOUserClient::free();
}

IOReturn DivoAcceleratorClient::clientMemoryForType(UInt32 type,
    IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if (!memory || !divoKmdOps || !divoKmdOps->cpu_memory)
        return kIOReturnUnsupported;
    *memory = (IOMemoryDescriptor *)divoKmdOps->cpu_memory(divoKmdCookie, type);
    if (!*memory)
        return kIOReturnNoMemory;
    if (options)
        *options = 0; /* Caller cache options (copyback) take precedence. */
    return kIOReturnSuccess;
}

IOReturn DivoAcceleratorClient::externalMethod(UInt32 selector,
    IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
    OSObject *target, void *reference)
{
    (void)dispatch; (void)target; (void)reference;
    if (!args || selector == 0 || selector >= DIVO_KMD_SELECTOR_COUNT ||
        !divoKmdOps || !divoKmdOps->method[selector])
        return kIOReturnUnsupported;
    if (args->structureInputSize != divoKmdInSize[selector] ||
        args->structureOutputSize != divoKmdOutSize[selector])
        return kIOReturnBadArgument;
    if (divoKmdInSize[selector] && !args->structureInput)
        return kIOReturnBadArgument;
    if (divoKmdOutSize[selector] && !args->structureOutput)
        return kIOReturnBadArgument;
    uint32_t outSize = divoKmdOutSize[selector];
    int rc = divoKmdOps->method[selector](divoKmdCookie,
        args->structureInput, args->structureInputSize,
        args->structureOutput, &outSize);
    if (rc) {
        IOLog("DIVO GPU KMD: sel=%u failed code=%d\n", selector, rc);
        return rc < 0 ? (IOReturn)rc : kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

IOReturn IOAcceleratorES::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    (void)owningTask; (void)securityID; (void)properties;
    divoAccelLastType = type;
    if (handler) *handler = NULL;
    if ((type >> 16) == 0x4147u && (type & 0xffffu)) {
        /* Progress marker from NativeAdrenoUserTest.h, never a connection. */
        return kIOReturnUnsupported;
    }
    if (type != DIVO_KMD_OPEN_TYPE) {
        divoAccelRefusals = divoAccelRefusals + 1;
        return kIOReturnUnsupported;
    }
    DivoAcceleratorClient *client = new DivoAcceleratorClient;
    if (!client || !client->initWithTask(owningTask, securityID, type, properties)) {
        if (client) client->release();
        divoAccelRefusals = divoAccelRefusals + 1;
        return kIOReturnNoResources;
    }
    if (!client->attach(this) || !client->start(this)) {
        client->detach(this);
        client->release();
        divoAccelRefusals = divoAccelRefusals + 1;
        return kIOReturnNotAttached;
    }
    *handler = client;
    divoAccelOpens = divoAccelOpens + 1;
    return kIOReturnSuccess;
}

extern "C" void divo_gpu_publish_counts(uint32_t *opens, uint32_t *refusals, uint32_t *last_type)
{
    if (opens) *opens = divoAccelOpens;
    if (refusals) *refusals = divoAccelRefusals;
    if (last_type) *last_type = divoAccelLastType;
}

extern "C" void divo_gpu_kmd_register(const struct divo_gpu_kmd_ops *ops, void *cookie)
{
    divoKmdOps = ops;
    divoKmdCookie = cookie;
}

extern "C" IOService *divo_gpu_publish_accelerator(IOService *provider, bool attach)
{
    static IOAcceleratorES *accel = NULL;
    if (!attach) {
        divo_gpu_kmd_register(NULL, NULL);
        if (accel) {
            accel->detach(provider);
            accel->release();
            accel = NULL;
        }
        return NULL;
    }
    if (accel) return accel;
    /* The class metaclass is registered statically at kernel load time; no
     * late kext or IOGraphicsFamily dependency is required on iOS 16. */
    accel = new IOAcceleratorES;
    if (!accel || !accel->init()) {
        if (accel) accel->release();
        accel = NULL;
        return NULL;
    }
    if (!accel->attach(provider) || !accel->start(provider)) {
        accel->detach(provider);
        accel->release();
        accel = NULL;
        return NULL;
    }
    accel->setName("IOAcceleratorES");
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    accel->setProperty("GPUChipID", (unsigned long long)0x43051401, 32);
    accel->setProperty("GPUModel", "Adreno750v2");
    accel->setProperty("NativeSandboxGrantProcess", "snapmetal-probe,backboardd,iconservicesagent,PosterBoard,SBRendererService,AegirPoster,CollectionsPoster,PhotosPosterProvider,GradientPosterExtension,EmojiPosterExtension,ExtragalacticPoster,PridePosterExtension,MercuryPosterExtension,DynamicBackgroundPosterExtension,GradientBackgroundPosterExtension,KaleidoscopePoster,WeatherPoster,UnityPoster,Unity2025Poster,RhizomePoster,LegacyPoster,ClockPosterExtension,InfographPoster,AvatarPosterExtension,AmbientPhotoFramePosterProvider,MonogramPosterExtension,LoadingPoster,MobileSlideShow,Preferences,MobileSafari,SafariViewService,com.apple.WebKit.GPU,com.apple.WebKit.WebContent");
    accel->registerService();
    return accel;
}
