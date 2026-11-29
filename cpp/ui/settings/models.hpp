#pragma once

// The Models settings section over `Services::models`: sign in to providers (OAuth logins, API key
// sources, other harnesses' accounts), the role picker (which model each omp role runs) and omp's
// model settings (role fallback chains, enabled models and providers, overrides, custom providers,
// the other harnesses' default models).

class QWidget;

namespace loa::ui {

struct Workbench;

// The section `SettingsHost` embeds; owned by the caller.
[[nodiscard]] QWidget* models_section(Workbench& wb);

} // namespace loa::ui
