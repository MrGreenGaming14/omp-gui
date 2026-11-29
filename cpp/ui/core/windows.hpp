#pragma once

// Detached transcript windows: a stored transcript read-only, or a running subagent's transcript
// polled while it runs and messageable while its harness takes messages. One window per key.

#include <QString>

#include "core/workbench.hpp"
#include "loa/bus/writer.hpp"
#include "loa/core/dom.hpp"

namespace loa::ui {

void open_transcript_window(Workbench& wb, const QString& key, const QString& title, core::Dom dom);
void open_subagent_window(Workbench& wb, const bus::SessionId& session, const QString& id, const QString& title);

} // namespace loa::ui
