#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <libudev.h>
extern "C" {
#include <libseat.h>
}
#include <xf86drmMode.h>

#define private public
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/backend/Session.hpp>
#undef private

using namespace Aquamarine;
using Hyprutils::Memory::CSharedPointer;
using Hyprutils::Memory::makeShared;

namespace {
    struct Port {
        drmModeConnector current{};
        drmModeConnector probed{};
        drmModeModeInfo  cachedMode{};
        drmModeModeInfo  actualMode{};
        unsigned         forcedReads = 0;
        unsigned         cachedReads = 0;
    };

    struct Card {
        std::array<Port, 2>     ports;
        std::array<uint32_t, 2> ids;
        drmModeRes              resources{};
    };

    std::unordered_map<int, Card*> cards;
    dev_t                         hotplugDevice;
    bool                          hotplugPending = false;

    void require(bool result, const char* message) {
        if (!result)
            throw std::runtime_error(message);
    }

    Port& port(int fd, uint32_t connector) {
        auto& card = *cards.at(fd);
        return card.ports.at(connector == card.ids[0] ? 0 : 1);
    }

    struct Kms : IDRMImplementation {
        bool commit(CSharedPointer<SDRMConnector>, SDRMConnectorCommitData&) override { return true; }
        bool reset() override { return true; }
        bool moveCursor(CSharedPointer<SDRMConnector>, bool) override { return true; }
    };

    void setMode(drmModeModeInfo& mode, uint16_t width) {
        mode = {.clock = 148500, .hdisplay = width, .htotal = 2200, .vdisplay = 1080, .vtotal = 1125, .type = DRM_MODE_TYPE_PREFERRED};
    }

    struct Rig {
        Card                                      first, second;
        CSharedPointer<CBackend>                  backend = CBackend::create({SBackendImplementationOptions{}}, SBackendOptions{});
        CSharedPointer<CDRMBackend>               integrated, discrete;
        Hyprutils::Signal::CHyprSignalListener    outputListener;
        std::vector<std::string>                  published;

        Rig(bool externalConnected) {
            backend->session          = makeShared<CSession>();
            backend->session->backend = backend;
            backend->session->active  = true;
            backend->session->udevHandle  = reinterpret_cast<udev*>(this);
            backend->session->udevMonitor = reinterpret_cast<udev_monitor*>(this);
            integrated = addCard(first, 0, true, externalConnected);
            discrete   = addCard(second, 1, false, true);
            backend->ready = true;
            outputListener = backend->events.newOutput.listen([this](const CSharedPointer<IOutput>& output) { published.push_back(output->name); });
            integrated->recheckOutputs();
            discrete->recheckOutputs();
            require(firstOutput(0)->modes.size() == 1, "The internal panel must be published");
            require((!!firstOutput(1)) == externalConnected, "Initial external state must match the probe");
            require(!!discrete->connectors[0]->output, "The second card must start with an external output");
            for (auto* card : {&first, &second}) {
                for (auto& sink : card->ports) {
                    sink.cachedReads = 0;
                    sink.forcedReads = 0;
                }
            }
        }

        ~Rig() {
            backend->session->udevHandle = nullptr;
            backend->session->udevMonitor = nullptr;
            cards.clear();
        }

        CSharedPointer<CDRMBackend> addCard(Card& card, unsigned index, bool internal, bool externalConnected) {
            card.ids = {51 + index * 2, 52 + index * 2};
            card.resources.count_connectors = internal ? 2 : 1;
            card.resources.connectors = card.ids.data();
            for (size_t i = 0; i < card.ports.size(); ++i) {
                auto& sink = card.ports[i];
                setMode(sink.actualMode, i == 0 ? 1920 : 2560);
                setMode(sink.cachedMode, 1280);
                sink.probed = {.connector_id = card.ids[i], .connector_type = static_cast<uint32_t>(i == 0 && internal ? DRM_MODE_CONNECTOR_eDP : DRM_MODE_CONNECTOR_HDMIA),
                               .connector_type_id = static_cast<uint32_t>(i + 1), .connection = i == 0 || externalConnected ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED,
                               .count_modes = i == 0 || externalConnected ? 1 : 0, .modes = &sink.actualMode};
                sink.current = sink.probed;
            }

            auto device = makeShared<CSessionDevice>(backend->session, "fake-drm");
            device->fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            require(device->fd >= 0, "Could not open fixture fd");
            device->dev = makedev(226, index);
            cards.emplace(device->fd, &card);
            backend->session->sessionDevices.push_back(device);

            auto drm = CSharedPointer<CDRMBackend>(new CDRMBackend(backend));
            drm->self = drm;
            drm->impl = makeShared<Kms>();
            drm->rendererRequired = false;
            require(drm->registerGPU(device), "Could not register fixture card");
            for (unsigned i = 0; i < 2; ++i) {
                auto crtc = makeShared<SDRMCRTC>();
                crtc->id = 30 + index * 2 + i;
                crtc->primary = makeShared<SDRMPlane>();
                drm->crtcs.push_back(crtc);
            }
            backend->implementations.push_back(drm);
            return drm;
        }

        CSharedPointer<CDRMOutput> firstOutput(size_t i) { return integrated->connectors.at(i)->output; }

        void dpms(bool enabled) {
            SDRMConnectorCommitData data{.enabled = enabled, .committed = COutputState::AQ_OUTPUT_STATE_ENABLED};
            integrated->connectors[0]->applyCommit(data);
        }

        void idle() {
            require(!backend->idle.pending.empty(), "An actual enable change must queue a DRM recheck");
            backend->dispatchIdle();
        }

        void hotplug(unsigned index) {
            hotplugDevice  = makedev(226, index);
            hotplugPending = true;
            // run only the recheck this hotplug queues
            auto queued = std::exchange(backend->idle.pending, {});
            backend->session->dispatchUdevEvents();
            backend->dispatchIdle();
            backend->idle.pending = std::move(queued);
        }
    };
}

extern "C" int libseat_open_device(struct libseat*, const char*, int*) { return -1; }
extern "C" drmModeResPtr drmModeGetResources(int fd) { return &cards.at(fd)->resources; }
extern "C" void drmModeFreeResources(drmModeResPtr) {}
extern "C" void drmModeFreeConnector(drmModeConnectorPtr) {}
extern "C" drmModeCrtcPtr drmModeGetCrtc(int, uint32_t) { return nullptr; }
extern "C" drmModeObjectPropertiesPtr drmModeObjectGetProperties(int, uint32_t, uint32_t) {
    static drmModeObjectProperties props{};
    return &props;
}
extern "C" void drmModeFreeObjectProperties(drmModeObjectPropertiesPtr) {}
extern "C" uint32_t drmModeConnectorGetPossibleCrtcs(int fd, const drmModeConnector* connector) {
    return connector->connector_id == cards.at(fd)->ids[0] ? 1 : 2;
}
extern "C" drmModeConnectorPtr drmModeGetConnector(int fd, uint32_t connector) {
    auto& sink = port(fd, connector);
    ++sink.forcedReads;
    sink.current = sink.probed;
    return &sink.probed;
}
extern "C" drmModeConnectorPtr drmModeGetConnectorCurrent(int fd, uint32_t connector) {
    auto& sink = port(fd, connector);
    ++sink.cachedReads;
    return &sink.current;
}

extern "C" udev_device* udev_monitor_receive_device(udev_monitor* monitor) {
    return std::exchange(hotplugPending, false) ? reinterpret_cast<udev_device*>(monitor) : nullptr;
}
extern "C" udev_device* udev_device_unref(udev_device*) { return nullptr; }
extern "C" const char* udev_device_get_sysname(udev_device*) { return "card0"; }
extern "C" const char* udev_device_get_devnode(udev_device*) { return "/dev/dri/card0"; }
extern "C" const char* udev_device_get_action(udev_device*) { return "change"; }
extern "C" dev_t udev_device_get_devnum(udev_device*) { return hotplugDevice; }
extern "C" const char* udev_device_get_property_value(udev_device*, const char* key) { return std::strcmp(key, "HOTPLUG") == 0 ? "1" : nullptr; }

int main() try {
    for (bool notifyFirst : {false, true}) {
        Rig rig(true);
        rig.dpms(true);
        rig.idle();
        rig.dpms(false);
        rig.first.ports[1].probed.connection = DRM_MODE_DISCONNECTED;
        rig.first.ports[1].probed.count_modes = 0;
        if (notifyFirst)
            rig.hotplug(0);
        const auto panelProbes = rig.first.ports[0].forcedReads;
        rig.idle();
        require(!rig.firstOutput(1), "Unplugged HDMI output survived a DPMS recheck");
        require(!rig.integrated->connectors[1]->crtc, "Unplugged HDMI retained its CRTC");
        require(rig.first.ports[0].forcedReads == panelProbes && rig.first.ports[0].cachedReads > 0, "DPMS reprobed an existing internal panel");
        if (!notifyFirst)
            rig.hotplug(0);
        require(!rig.firstOutput(1), "Hotplug resurrected the disconnected output");

        auto& external = rig.first.ports[1];
        external.probed.connection = DRM_MODE_CONNECTED;
        external.probed.count_modes = 1;
        external.current.connection = DRM_MODE_CONNECTED;
        external.current.count_modes = notifyFirst ? 1 : 0;
        external.current.modes = &external.cachedMode;
        rig.dpms(true);
        if (notifyFirst)
            rig.hotplug(0);
        rig.idle();
        require(rig.firstOutput(1) && rig.firstOutput(1)->modes.size() == 1, "Connected HDMI was published without the probed modes");
        require(rig.firstOutput(1)->modes.front()->pixelSize.x == 2560, "Connected HDMI used a stale mode");
        require(std::count(rig.published.begin(), rig.published.end(), "HDMI-A-2") == 2, "Reconnect did not publish one new HDMI output");
        require(rig.integrated->connectors[1]->crtc == rig.integrated->crtcs[1], "Reconnected HDMI did not reuse its CRTC");
        if (!notifyFirst)
            rig.hotplug(0);
        require(rig.firstOutput(1)->modes.front()->pixelSize.x == 2560, "Hotplug did not preserve the current mode list");
    }

    Rig rig(true);
    rig.second.ports[0].probed.connection = DRM_MODE_DISCONNECTED;
    rig.second.ports[0].probed.count_modes = 0;
    rig.backend->recheckDrmOutputsAfterResume();
    require(!rig.discrete->connectors[0]->output, "Resume missed the GPU without an output commit or hotplug");
    require(rig.second.ports[0].forcedReads > 0, "Resume did not probe the other GPU");
    require(rig.first.ports[0].cachedReads > 0 && rig.first.ports[0].forcedReads == 0, "Resume reprobed a fixed panel");
    Rig reactivated(true);
    reactivated.first.ports[1].probed.connection = DRM_MODE_DISCONNECTED;
    reactivated.first.ports[1].probed.count_modes = 0;
    reactivated.backend->session->events.changeActive.emit();
    require(!reactivated.firstOutput(1), "Seat activation missed an external unplug");
    require(reactivated.first.ports[0].forcedReads && reactivated.second.ports[0].forcedReads, "Seat activation skipped a card or fixed-panel probe");

    std::cout << "DPMS, delayed and early hotplug, CRTC reuse, fixed-panel caching and multi-GPU resume passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
