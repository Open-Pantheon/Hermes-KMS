// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise libkwin's compositor-side allocator without starting a compositor.
// No SET_OUTPUT, modeset, atomic commit or reads of the desktop.
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QMap>
#include <QScopeGuard>
#include <QFileInfo>
#include <QRegularExpression>
#include <config-kwin.h>
#include <core/drmdevice.h>
#include <core/gpumanager.h>
#include <core/outputlayer.h>
#include <opengl/egldisplay.h>
#include <opengl/eglswapchain.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <gbm.h>
#include <optional>
#include <sys/stat.h>
#include <xf86drmMode.h>
#include "pixels.h"

using namespace KWin;

static FormatModifierMap primaryFormats(int fd)
{
    FormatModifierMap result;
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1))
        return result;
    auto planes = drmModeGetPlaneResources(fd);
    if (!planes)
        return result;
    // All outputs on a Hermes card have the same primary plane capabilities.
    for (uint32_t i = 0; i < planes->count_planes && result.isEmpty(); ++i) {
        auto props = drmModeObjectGetProperties(fd, planes->planes[i], DRM_MODE_OBJECT_PLANE);
        if (!props)
            continue;
        bool primary = false;
        uint32_t blobId = 0;
        for (uint32_t j = 0; j < props->count_props; ++j) {
            auto prop = drmModeGetProperty(fd, props->props[j]);
            if (!prop)
                continue;
            if (!strcmp(prop->name, "type"))
                primary = props->prop_values[j] == DRM_PLANE_TYPE_PRIMARY;
            if (!strcmp(prop->name, "IN_FORMATS"))
                blobId = props->prop_values[j];
            drmModeFreeProperty(prop);
        }
        drmModeFreeObjectProperties(props);
        if (!primary || !blobId)
            continue;
        if (auto blob = drmModeGetPropertyBlob(fd, blobId)) {
            drmModeFormatModifierIterator it{};
            while (drmModeFormatModifierBlobIterNext(blob, &it))
                result[it.fmt].insert(it.mod);
            drmModeFreePropertyBlob(blob);
        }
    }
    drmModeFreePlaneResources(planes);
    return result;
}

// Empty format lists preserve the legacy all-format profile. A measured
// candidate always has explicit fourccs, even if all formats passed.
using Profile = QMap<uint64_t, QStringList>;
static constexpr int maxExtras = 15;
static const QStringList primaryNames{"XR24", "AR24", "XR30", "AR30", "XB30", "AB30"};

static QString fourccName(uint32_t format)
{
    char name[4];
    for (unsigned i = 0; i < 4; ++i)
        name[i] = (format >> (8 * i)) & 0xff;
    return QString::fromLatin1(name, 4);
}

static QString profileText(const Profile &profile)
{
    QStringList entries;
    for (auto [mod, formats] : profile.asKeyValueRange()) {
        auto entry = QStringLiteral("0x%1").arg(mod, 16, 16, QLatin1Char('0'));
        if (!formats.isEmpty()) {
            // KWin can break format preference ties differently between runs.
            QStringList ordered;
            for (const auto &name : primaryNames) {
                if (formats.contains(name))
                    ordered.append(name);
            }
            entry += ":" + ordered.join('+');
        }
        entries.append(entry);
    }
    return entries.join(',');
}

struct Experiment
{
    std::optional<uint64_t> testModifier;
    Profile profile;
    bool sweep = false;
    bool retrySinglePlane = false;
    bool checkPixels = false;
};

struct Results
{
    int allocated = 0;
    int egl = 0;
    int prime = 0;
    int registered = 0;
    int nonLinear = 0;
    int verified = 0;
    Profile verifiedExtras;
    bool cleanupFailed = false;
};

// EglSwapchain::create returns null both on allocator failure and when the
// allocated DMA-BUF cannot be imported as a GL framebuffer. Record the boundary.
class AllocationProbe final : public GraphicsBufferAllocator
{
public:
    AllocationProbe(GraphicsBufferAllocator *allocator, bool retry)
        : backend(allocator), retrySinglePlane(retry) {}
    bool allocated = false;
    GraphicsBuffer *allocate(const GraphicsBufferOptions &options) override
    {
        auto remaining = options;
        while (auto buffer = backend->allocate(remaining)) {
            const auto *attrs = buffer->dmabufAttributes();
            if (!attrs) {
                buffer->drop();
                break;
            }
            // Hermes uses packed RGB. Simulate rejecting auxiliary planes
            // without ever broadening the EGL/primary intersection.
            if (retrySinglePlane && attrs->planeCount > 1 && remaining.modifiers.size() > 1
                && attrs->modifier != DRM_FORMAT_MOD_INVALID && remaining.modifiers.contains(attrs->modifier)) {
                printf(" rejected=0x%016" PRIx64 "/%dplanes", attrs->modifier, attrs->planeCount);
                remaining.modifiers.removeAll(attrs->modifier);
                buffer->drop();
                continue;
            }
            allocated = true;
            printf(" gbm=ok planes=%d modifier=0x%016" PRIx64, attrs->planeCount, attrs->modifier);
            return buffer;
        }
        printf(" gbm=failed");
        return nullptr;
    }
private:
    GraphicsBufferAllocator *backend;
    const bool retrySinglePlane;
};

// Import into our own non-master fd and immediately remove the framebuffer.
// The same GEM handle can occur on more than one plane.
static void registerBuffer(int fd, const DmaBufAttributes &a, Results &results,
                           EglContext *context, GLFramebuffer *target)
{
    if (a.planeCount < 1 || a.planeCount > 4 || a.modifier == DRM_FORMAT_MOD_INVALID) {
        printf(" invalid explicit layout");
        return;
    }
    std::array<uint32_t, 4> handles{};
    auto cleanup = qScopeGuard([&] {
        for (auto it = handles.begin(); it != handles.end(); ++it) {
            if (*it && std::find(handles.begin(), it, *it) == it)
                drmCloseBufferHandle(fd, *it);
        }
    });
    std::array<uint64_t, 4> mods{};
    for (int i = 0; i < a.planeCount; ++i) {
        if (drmPrimeFDToHandle(fd, a.fd[i].get(), &handles[i])) {
            printf(" PRIME[%d]=%s", i, strerror(errno));
            return;
        }
        mods[i] = a.modifier;
    }
    ++results.prime;
    printf(" PRIME=ok");
    uint32_t fb = 0;
    if (drmModeAddFB2WithModifiers(fd, a.width, a.height, a.format, handles.data(),
                                  a.pitch.data(), a.offset.data(), mods.data(), &fb,
                                  DRM_MODE_FB_MODIFIERS)) {
        const int error = errno;
        printf(" ADDFB2=%s", strerror(error));
        if (error == EINVAL && a.planeCount > 1)
            printf(" (Hermes packed RGB expects one memory plane)");
        return;
    }
    ++results.registered;
    results.nonLinear += a.modifier != DRM_FORMAT_MOD_LINEAR;
    printf(" ADDFB2=ok");
    if (target) {
        const bool ok = verifyPixels(fd, handles[0], a, context, target);
        results.verified += ok;
        if (ok && a.modifier != DRM_FORMAT_MOD_LINEAR)
            results.verifiedExtras[a.modifier].append(fourccName(a.format));
        printf(" pixels=%s", ok ? "ok" : "failed");
    }
    if (drmModeRmFB(fd, fb)) {
        printf(" RMFB=%s", strerror(errno));
        results.cleanupFailed = true;
    }
}

static void tryLayout(DrmDevice *card, const std::shared_ptr<EglContext> &context,
                      QSize size, uint32_t fourcc, const ModifierList &layouts,
                      const Experiment &experiment, Results &results)
{
    if (layouts.isEmpty())
        return;
    AllocationProbe allocator(card->allocator(), experiment.retrySinglePlane);
    auto chain = EglSwapchain::create(&allocator, context, {
        .size = size, .format = fourcc, .modifiers = layouts, .scanout = true,
    });
    auto slot = chain ? chain->acquire() : nullptr;
    results.allocated += allocator.allocated;
    if (!slot) {
        if (allocator.allocated)
            printf(" EGL-slot=failed");
        return;
    }
    ++results.egl;
    printf(" EGL-slot=ok");
    const auto &attrs = *slot->buffer()->dmabufAttributes();
    if (!layouts.contains(attrs.modifier)) {
        printf(" outside negotiated layouts");
        return;
    }
    registerBuffer(card->fileDescriptor(), attrs, results, context.get(),
                   experiment.checkPixels ? slot->framebuffer() : nullptr);
}

static int probe(DrmDevice *card, RenderDevice *gpu, RenderDevice *match, QSize size,
                 const Experiment &experiment)
{
    const int fd = card->fileDescriptor();
    printf("pairing: requested=%s compatible=%s software=%s\n", qPrintable(gpu->path()),
           match ? qPrintable(match->path()) : "none",
           match ? (match->isSoftwareDevice() ? "yes" : "no") : "unknown");
    // The preload returns the KMS fd to libkwin for dumb allocations. This
    // call comes from the probe itself, so we see GBM's real backing node.
    struct stat backing{};
    if (fstat(gbm_device_get_fd(card->gbmDevice()), &backing)) {
        perror("GBM backing device");
        return 1;
    }
    const bool routed = backing.st_rdev == gpu->deviceId();
    printf("allocator: GBM backing node=%s\n", routed ? "requested GPU" :
           backing.st_rdev == card->deviceId() ? "Hermes card" : "other");

    uint64_t cap = 0;
    auto plane = primaryFormats(fd);
    if (plane.isEmpty() || drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) || !cap) {
        fprintf(stderr, "Cannot probe explicit layouts without IN_FORMATS and ADDFB2 modifiers\n");
        return 1;
    }
    // Mirror the configfs list on each primary format without modifying the card.
    if (!experiment.profile.isEmpty()) {
        for (auto [format, layouts] : plane.asKeyValueRange()) {
            layouts = ModifierList{DRM_FORMAT_MOD_LINEAR};
            for (auto [mod, names] : experiment.profile.asKeyValueRange()) {
                if (names.isEmpty() || names.contains(fourccName(format)))
                    layouts.insert(mod);
            }
        }
        printf("simulated primary profile: %s\n", qPrintable(profileText(experiment.profile)));
    }
    const auto formats = OutputLayer::filterAndSortFormats(plane, 0, BackendOutput::ColorPowerTradeoff::PreferAccuracy);
    if (formats.isEmpty() || !gpu->eglDisplay() || gpu->eglDisplay()->isSoftwareRenderer()) {
        fprintf(stderr, "No primary formats or no hardware EGL renderer\n");
        return 1;
    }
    const auto eglNode = gpu->eglDisplay()->renderNode();
    printf("EGL render node: %s\n", eglNode.isEmpty() ? "unknown" : qPrintable(eglNode));
    if (!eglNode.isEmpty()) {
        struct stat eglDevice{};
        if (stat(qPrintable(eglNode), &eglDevice) || eglDevice.st_rdev != gpu->deviceId()) {
            fprintf(stderr, "Cannot match EGL render node to the requested GPU\n");
            return 1;
        }
    }
    const auto &renderable = gpu->eglDisplay()->nonExternalOnlySupportedDrmFormats();
    // EglGbmLayerSurface::createSurface in 6.8.4 can force BufferTarget::Dumb
    // even when both devices match and MultiGpuImportMode is None.
    const bool onlyLinear = std::ranges::all_of(formats, [&](const FormatInfo &f) {
        return plane.value(f.drmFormat) == ModifierList{DRM_FORMAT_MOD_LINEAR};
    });
    const bool supportsLinear = std::ranges::any_of(formats, [&](const FormatInfo &f) {
        return renderable.containsFormat(f.drmFormat, DRM_FORMAT_MOD_LINEAR);
    });
    const bool forcedDumb = match == gpu && onlyLinear && !supportsLinear;
    printf("%s primary: %dx%d linear-only=%d EGL-renderable-linear=%d forced-dumb=%s\n",
           experiment.profile.isEmpty() ? "current" : "simulated",
           size.width(), size.height(), onlyLinear, supportsLinear,
           match != gpu ? "n/a" : (forcedDumb ? "yes" : "no"));
    if (experiment.retrySinglePlane)
        printf("simulated allocator retry: exclude auxiliary-plane layouts when alternatives exist\n");
    const auto testModifier = experiment.testModifier;
    const bool sweep = experiment.sweep;
    if (testModifier)
        printf("isolated override: 0x%016" PRIx64 " (ignoring plane list, no configuration change)\n",
               *testModifier);
    const auto context = gpu->eglContext();
    if (!context) {
        fprintf(stderr, "No EGL context for requested GPU\n");
        return 1;
    }
    if (sweep)
        printf("sweep: one explicit EGL modifier at a time, including unadvertised layouts\n");
    Results results;
    int attempts = 0;
    for (const FormatInfo &format : formats) {
        const auto fourcc = format.drmFormat;
        const auto name = fourccName(fourcc);
        const auto available = renderable.value(fourcc);
        if (sweep || testModifier) {
            // An explicit test never drops the modifier or tries another one.
            const auto selected = testModifier ? ModifierList{*testModifier} : available;
            for (uint64_t mod : selected) {
                if (mod == DRM_FORMAT_MOD_INVALID)
                    continue;
                printf("%s test=0x%016" PRIx64 " advertised=%d", qPrintable(name), mod,
                       plane.containsFormat(fourcc, mod));
                if (!available.contains(mod))
                    printf(" EGL=not-renderable");
                else
                    tryLayout(card, context, size, fourcc, {mod}, experiment, results);
                ++attempts;
                putchar('\n');
            }
        } else {
            // Pass the entire intersection to GBM, preserving EGL order.
            const auto common = available.intersected(plane.value(fourcc));
            printf("%s candidates=%lld", qPrintable(name), static_cast<long long>(common.size()));
            tryLayout(card, context, size, fourcc, common, experiment, results);
            ++attempts;
            putchar('\n');
        }
    }
    const int registered = results.registered;
    printf("allocated=%d EGL-slots=%d PRIME=%d registered=%d/%d non-linear=%d (no display commit)\n",
           results.allocated, results.egl, results.prime, registered, attempts, results.nonLinear);
    if (results.cleanupFailed)
        return 1;
    if (experiment.checkPixels) {
        printf("verified=%d/%d registered buffers\n", results.verified, registered);
        if (results.verified != registered)
            return 4;
        if (sweep && match == gpu && routed && !results.verifiedExtras.isEmpty()) {
            if (results.verifiedExtras.size() > maxExtras)
                printf("Too many verified layouts for one profile. Select up to %d manually.\n", maxExtras);
            else
                printf("configfs-candidate=%s\n", qPrintable(profileText(results.verifiedExtras)));
        }
    }
    if (testModifier || sweep)
        return registered ? 0 : 3;
    return match == gpu && routed && !forcedDumb && registered ? 0 : 3;
}

int main(int argc, char **argv)
{
    // Keep KWin's EGL diagnostics in the same terminal as the probe.
    qputenv("QT_FORCE_STDERR_LOGGING", "1");
    QCoreApplication app(argc, argv);
    QCommandLineParser args;
    args.setApplicationDescription("Test KWin 6.8 pairing, EGL allocation and Hermes framebuffer registration without a modeset.");
    args.addHelpOption();
    args.addOption({"card", "Hermes-KMS primary node", "path"});
    args.addOption({"gpu", "GPU render node", "path"});
    args.addOption({"width", "Width in pixels", "pixels", "2560"});
    args.addOption({"height", "Height in pixels", "pixels", "1440"});
    args.addOption({"test-modifier", "Try an explicit EGL layout even outside IN_FORMATS", "0xHEX"});
    args.addOption({"sweep", "Try each explicit EGL layout separately, including unadvertised ones"});
    args.addOption({"profile", "Simulate scanout_modifiers with optional per-format restrictions", "0xHEX[:AR24+XR24],..."});
    args.addOption({"retry-single-plane", "Retry other negotiated modifiers when GBM returns auxiliary planes"});
    args.addOption({"verify-pixels", "Draw and verify a private GPU pattern through PRIME re-export and EGL re-import"});
    if (!args.parse(app.arguments())) {
        fprintf(stderr, "%s\n", qPrintable(args.errorText()));
        args.showHelp(2);
    }
    if (args.isSet("help") || args.isSet("help-all"))
        args.showHelp();
    Experiment experiment;
    experiment.checkPixels = args.isSet("verify-pixels");
    experiment.sweep = args.isSet("sweep");
    experiment.retrySinglePlane = args.isSet("retry-single-plane");
    if (experiment.retrySinglePlane && (experiment.sweep || args.isSet("test-modifier")))
        args.showHelp(2);
    if (args.isSet("test-modifier") || args.isSet("profile")) {
        const bool profile = args.isSet("profile");
        if (experiment.sweep || args.values("test-modifier").size() + args.values("profile").size() != 1)
            args.showHelp(2);
        const auto tokens = args.value(profile ? "profile" : "test-modifier").split(',');
        if (tokens.size() > (profile ? maxExtras : 1))
            args.showHelp(2);
        const QRegularExpression hex(QStringLiteral("\\A0x[0-9a-fA-F]{1,16}\\z"));
        for (const auto &token : tokens) {
            const auto parts = token.split(':');
            if (parts.size() > (profile ? 2 : 1) || !hex.match(parts.first()).hasMatch())
                args.showHelp(2);
            const uint64_t mod = parts.first().toULongLong(nullptr, 16);
            if (mod == DRM_FORMAT_MOD_INVALID)
                args.showHelp(2);
            if (!profile) {
                experiment.testModifier = mod;
                continue;
            }
            if (mod == DRM_FORMAT_MOD_LINEAR || experiment.profile.contains(mod))
                args.showHelp(2);
            QStringList names;
            if (parts.size() == 2) {
                names = parts.last().split('+');
                if (names.removeDuplicates() || !std::ranges::all_of(names, [&](const QString &name) {
                        return primaryNames.contains(name);
                    }))
                    args.showHelp(2);
            }
            experiment.profile.insert(mod, names);
        }
    }
    const auto cardPath = QFileInfo(args.value("card")).canonicalFilePath();
    const auto gpuPath = QFileInfo(args.value("gpu")).canonicalFilePath();
    const QSize size(args.value("width").toInt(), args.value("height").toInt());
    struct stat st{};
    if (!args.positionalArguments().isEmpty() || !cardPath.startsWith("/dev/dri/card")
        || !gpuPath.startsWith("/dev/dri/renderD") || stat(qPrintable(gpuPath), &st)
        || !S_ISCHR(st.st_mode) || size.isEmpty() || size.width() > 16384 || size.height() > 16384
        || QFileInfo::exists("/sys/class/drm/" + QFileInfo(gpuPath).fileName() + "/device/hermes_kms_role")
        || !QFileInfo::exists("/sys/class/drm/" + QFileInfo(cardPath).fileName() + "/device/hermes_kms_role")) {
        args.showHelp(2);
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    qputenv("KWIN_RENDER_NODES", gpuPath.toLocal8Bit());
    qputenv("HERMES_KMS_PAIR_GPU", gpuPath.toLocal8Bit());
    printf("libkwin headers %s, explicit primary plane test\n", KWIN_PLUGIN_VERSION_STRING);
    if (qEnvironmentVariableIsSet("KWIN_DRM_USE_MODIFIERS"))
        fprintf(stderr, "This explicit test ignores KWIN_DRM_USE_MODIFIERS. Check the compositor's setting.\n");
    GpuManager manager;
    auto card = DrmDevice::open(cardPath);
    if (!card || card->driverName() != "hermes-kms" || !card->isKMS() || drmIsMaster(card->fileDescriptor())) {
        fprintf(stderr, "Expected a non-master Hermes-KMS primary fd\n");
        return 1;
    }
    printf("discovery: opened %s (%s)\n", qPrintable(cardPath), card->driverName().constData());
    auto gpu = manager.findDevice(st.st_rdev);
    if (!gpu || !gpu->drmDevice() || drmGetNodeTypeFromFd(gpu->drmDevice()->fileDescriptor()) != DRM_NODE_RENDER) {
        fprintf(stderr, "KWin did not open the requested render node\n");
        return 1;
    }
    return probe(card.get(), gpu, manager.compatibleRenderDevice(card.get()), size, experiment);
}
