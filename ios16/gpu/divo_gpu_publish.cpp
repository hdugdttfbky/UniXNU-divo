/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * iOS 16 IOAcceleratorES-compatible registry service for the Adreno 750v2
 * Metal plugin (NativeAdrenoMetal.bundle). The iOS 16 _MTLRegisterDevices
 * discovery chain matches IOServiceMatching("IOAcceleratorES"), reads
 * MetalPluginName / MetalPluginClassName and loads
 * /System/Library/Extensions/<MetalPluginName>.bundle.
 *
 * This class carries no operational overrides beyond IOService (matching the
 * audited iOS 17 / iPadOS 27 IOAcceleratorES 136-byte base ABI); it only
 * adds a user client entry point that counts opens with type 0x4147 ('AG')
 * and rejects everything else cleanly. Publishing is gated on the complete
 * verified GPU hardware chain and the explicit gpu.hfi.publish command.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include "divo_gpu_publish.h"

class DivoAcceleratorES : public IOService {
    OSDeclareDefaultStructors(DivoAcceleratorES)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
        OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DivoAcceleratorES, IOService)

/* IOUserClient declares private/abstract structors; instantiate a minimal
 * concrete subclass for the counting-only open shell. */
class DivoAcceleratorClient : public IOUserClient {
    OSDeclareDefaultStructors(DivoAcceleratorClient)
};
OSDefineMetaClassAndStructors(DivoAcceleratorClient, IOUserClient)

static volatile uint32_t divoAccelOpens, divoAccelRefusals;
static volatile uint32_t divoAccelLastType;

IOReturn DivoAcceleratorES::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    (void)owningTask; (void)securityID; (void)properties;
    divoAccelLastType = type;
    if (handler) *handler = NULL;
    if ((type >> 16) == 0x4147u && (type & 0xffffu)) {
        /* Progress marker from NativeAdrenoUserTest.h, never a connection. */
        return kIOReturnUnsupported;
    }
    if (type != 0x4147u) {
        divoAccelRefusals = divoAccelRefusals + 1;
        return kIOReturnUnsupported;
    }
    /* No user client binary protocol is published yet: accept the open only
     * through a minimal IOUserClient shell so Metal discovery can reach
     * initWithAcceleratorPort: and report its status in the boot log. */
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

extern "C" IOService *divo_gpu_publish_accelerator(IOService *provider, bool attach)
{
    static DivoAcceleratorES *accel = NULL;
    if (!attach) {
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
    accel = new DivoAcceleratorES;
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
    accel->setName("DivoAcceleratorES");
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    accel->setProperty("GPUChipID", (unsigned long long)0x43051401, 32);
    accel->setProperty("GPUModel", "Adreno750v2");
    accel->setProperty("NativeSandboxGrantProcess", "backboardd,iconservicesagent,PosterBoard,SBRendererService,AegirPoster,CollectionsPoster,PhotosPosterProvider,GradientPosterExtension,EmojiPosterExtension,ExtragalacticPoster,PridePosterExtension,MercuryPosterExtension,DynamicBackgroundPosterExtension,GradientBackgroundPosterExtension,KaleidoscopePoster,WeatherPoster,UnityPoster,Unity2025Poster,RhizomePoster,LegacyPoster,ClockPosterExtension,InfographPoster,AvatarPosterExtension,AmbientPhotoFramePosterProvider,MonogramPosterExtension,LoadingPoster,MobileSlideShow,Preferences,MobileSafari,SafariViewService,com.apple.WebKit.GPU,com.apple.WebKit.WebContent");
    accel->registerService();
    return accel;
}
