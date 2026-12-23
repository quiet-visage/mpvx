// Linux backend of mpvx/platform/desktop.hpp: NetworkManager and the notification portal.
#if defined(__ANDROID__)
#error "src/platform/linux is never compiled for Android"
#endif

#include "mpvx/platform/desktop.hpp"

#if MPVX_HAVE_PORTAL
#include <systemd/sd-bus.h>
#endif

#include <cstdint>
#include <thread>
#include <utility>

namespace mpvx::platform {

// NetworkManager's Metered property: 1 (yes) or 3 (guess yes).
bool network_metered() {
#if MPVX_HAVE_PORTAL
    sd_bus* bus = nullptr;
    if (sd_bus_open_system(&bus) < 0) return false;
    std::uint32_t metered = 0;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    const int r = sd_bus_get_property_trivial(bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
                                              "org.freedesktop.NetworkManager", "Metered", &err, 'u', &metered);
    sd_bus_error_free(&err);
    sd_bus_flush_close_unref(bus);
    return r >= 0 && (metered == 1 || metered == 3);
#else
    return false;
#endif
}

void desktop_notify(std::string id, std::string title, std::string body) {
#if MPVX_HAVE_PORTAL
    std::thread([id = std::move(id), title = std::move(title), body = std::move(body)] {
        sd_bus* bus = nullptr;
        if (sd_bus_open_user(&bus) < 0) return;
        sd_bus_message* m = nullptr;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        if (sd_bus_message_new_method_call(bus, &m, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                           "org.freedesktop.portal.Notification", "AddNotification") >= 0) {
            sd_bus_message_append(m, "s", id.c_str());
            sd_bus_message_open_container(m, 'a', "{sv}");
            sd_bus_message_append(m, "{sv}", "title", "s", title.c_str());
            sd_bus_message_append(m, "{sv}", "body", "s", body.c_str());
            sd_bus_message_close_container(m);
            (void)sd_bus_call(bus, m, 5'000'000, &err, nullptr);
            sd_bus_message_unref(m);
        }
        sd_bus_error_free(&err);
        sd_bus_flush_close_unref(bus);
    }).detach();
#else
    (void)id;
    (void)title;
    (void)body;
#endif
}

} // namespace mpvx::platform
