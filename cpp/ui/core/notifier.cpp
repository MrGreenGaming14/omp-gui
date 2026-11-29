#include "core/workbench.hpp"

#if defined(__linux__)
#include <libnotify/notify.h>
#endif

namespace loa::ui {

Result<> desktop_notify(const std::string& heading, const std::string& summary) {
#if defined(__linux__)
    if (!notify_is_initted() && !notify_init("loa")) return fail(Errc::unsupported, "libnotify could not be initialized");
    NotifyNotification* n = notify_notification_new(heading.c_str(), summary.c_str(), nullptr);
    GError* error = nullptr;
    const bool shown = notify_notification_show(n, &error);
    g_object_unref(G_OBJECT(n));
    if (shown) return {};
    std::string reason = error ? error->message : "notification not shown";
    if (error) g_error_free(error);
    return fail(Errc::io, "system notification failed: " + reason);
#else
    (void)heading, (void)summary;
    return fail(Errc::unsupported, "desktop notifications are not supported on this platform");
#endif
}

} // namespace loa::ui
