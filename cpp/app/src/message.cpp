// The one TU that compiles the app's message families' copy, move and destroy
// (`loa/runtime/thin.hpp`).

#include "loa/app/message.hpp"

#include "loa/app/area.hpp"
#include "loa/app/task.hpp"
#include "loa/app/windows.hpp"
#include "loa/runtime/thin_impl.hpp"

LOA_THIN_INSTANTIATE(loa::app::Message);
LOA_THIN_INSTANTIATE(loa::app::Request);
LOA_THIN_INSTANTIATE(loa::app::UiOp);
LOA_THIN_INSTANTIATE(loa::app::WindowMessage);
