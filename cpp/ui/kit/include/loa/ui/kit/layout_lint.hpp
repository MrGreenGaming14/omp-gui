#pragma once

// Geometry checks for laid-out widget trees: finds content Qt clips silently. Used by every
// `--smoke` screen and, with `LOA_LAYOUT_LINT=1`, by the running app.

#include <string>
#include <vector>

class QWidget;

namespace loa::ui::kit {

// Visible widgets under `root` (inclusive) whose content does not fit:
// - a button with an inner layout narrower or shorter than that layout's minimum size
//   (`QPushButton::sizeHint` ignores child layouts; use `LayoutButton`);
// - a single-line label narrower than its text, unless it sets the `loa_clip_ok` property
//   (deliberately clipped text, such as one-line descriptions);
// - a child that extends past its parent's edges (outside scroll areas).
// Each entry names the widget by its object/accessible name path and the sizes involved.
[[nodiscard]] std::vector<std::string> layout_problems(const QWidget& root);

} // namespace loa::ui::kit
