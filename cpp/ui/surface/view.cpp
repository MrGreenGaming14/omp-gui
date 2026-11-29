#include "surface/view.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <mutex>
#include <thread>

#include <QFocusEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QThreadPool>
#include <QVBoxLayout>
#include <QWheelEvent>

#include "core/async.hpp"
#include "core/workbench.hpp"
#include "kit/widgets.hpp"
#include "loa/surfaces/pixels.hpp"
#include "loa/surfaces/proto.hpp"
#ifdef LOA_SURFACES_REMOTE_VIDEO
#include "loa/surfaces/video.hpp"
#endif

namespace loa::ui {

namespace {

namespace in = cs::input;
constexpr float LINE_PX = 40.0F;
constexpr float MIN_ZOOM = 0.25F, MAX_ZOOM = 4.0F, ZOOM_STEP = 1.25F;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

std::uint64_t now_us() {
    static const auto start = std::chrono::steady_clock::now();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}

// Text with a control character (C0, DEL or C1) types nothing visible.
bool has_control(std::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7f) return true;
        if (c == 0xc2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) <= 0x9f &&
            static_cast<unsigned char>(s[i + 1]) >= 0x80)
            return true;
    }
    return false;
}

struct Named {
    int qt;
    std::string_view w3c;
};
constexpr std::array NAMED{
    Named{Qt::Key_Space, " "}, Named{Qt::Key_Escape, "Escape"}, Named{Qt::Key_Tab, "Tab"}, Named{Qt::Key_Backtab, "Tab"},
    Named{Qt::Key_Backspace, "Backspace"}, Named{Qt::Key_Return, "Enter"}, Named{Qt::Key_Enter, "Enter"},
    Named{Qt::Key_Insert, "Insert"}, Named{Qt::Key_Delete, "Delete"}, Named{Qt::Key_Pause, "Pause"},
    Named{Qt::Key_Print, "PrintScreen"}, Named{Qt::Key_Clear, "Clear"}, Named{Qt::Key_Home, "Home"}, Named{Qt::Key_End, "End"},
    Named{Qt::Key_Left, "ArrowLeft"}, Named{Qt::Key_Up, "ArrowUp"}, Named{Qt::Key_Right, "ArrowRight"},
    Named{Qt::Key_Down, "ArrowDown"}, Named{Qt::Key_PageUp, "PageUp"}, Named{Qt::Key_PageDown, "PageDown"},
    Named{Qt::Key_Shift, "Shift"}, Named{Qt::Key_Control, "Control"}, Named{Qt::Key_Meta, "Meta"},
    Named{Qt::Key_Super_L, "Meta"}, Named{Qt::Key_Super_R, "Meta"}, Named{Qt::Key_Alt, "Alt"},
    Named{Qt::Key_AltGr, "AltGraph"}, Named{Qt::Key_CapsLock, "CapsLock"}, Named{Qt::Key_NumLock, "NumLock"},
    Named{Qt::Key_ScrollLock, "ScrollLock"}, Named{Qt::Key_Menu, "ContextMenu"}, Named{Qt::Key_Hyper_L, "Hyper"},
    Named{Qt::Key_Hyper_R, "Hyper"}, Named{Qt::Key_Help, "Help"}, Named{Qt::Key_VolumeDown, "AudioVolumeDown"},
    Named{Qt::Key_VolumeUp, "AudioVolumeUp"}, Named{Qt::Key_VolumeMute, "AudioVolumeMute"},
    Named{Qt::Key_MediaPlay, "MediaPlay"}, Named{Qt::Key_MediaStop, "MediaStop"},
    Named{Qt::Key_MediaPrevious, "MediaTrackPrevious"}, Named{Qt::Key_MediaNext, "MediaTrackNext"},
    Named{Qt::Key_MediaPause, "MediaPause"}, Named{Qt::Key_MediaTogglePlayPause, "MediaPlayPause"},
    Named{Qt::Key_Back, "BrowserBack"}, Named{Qt::Key_Forward, "BrowserForward"}, Named{Qt::Key_Refresh, "BrowserRefresh"},
    Named{Qt::Key_Copy, "Copy"}, Named{Qt::Key_Cut, "Cut"}, Named{Qt::Key_Paste, "Paste"},
};

#if defined(__linux__)
// Linux evdev key codes (`input-event-codes.h`) to W3C `KeyboardEvent.code`.
std::string_view evdev_code(std::uint32_t k) {
    static constexpr std::array<std::string_view, 128> LOW{
        "", "Escape", "Digit1", "Digit2", "Digit3", "Digit4", "Digit5", "Digit6", "Digit7", "Digit8", "Digit9", "Digit0",
        "Minus", "Equal", "Backspace", "Tab", "KeyQ", "KeyW", "KeyE", "KeyR", "KeyT", "KeyY", "KeyU", "KeyI", "KeyO", "KeyP",
        "BracketLeft", "BracketRight", "Enter", "ControlLeft", "KeyA", "KeyS", "KeyD", "KeyF", "KeyG", "KeyH", "KeyJ", "KeyK",
        "KeyL", "Semicolon", "Quote", "Backquote", "ShiftLeft", "Backslash", "KeyZ", "KeyX", "KeyC", "KeyV", "KeyB", "KeyN",
        "KeyM", "Comma", "Period", "Slash", "ShiftRight", "NumpadMultiply", "AltLeft", "Space", "CapsLock", "F1", "F2", "F3",
        "F4", "F5", "F6", "F7", "F8", "F9", "F10", "NumLock", "ScrollLock", "Numpad7", "Numpad8", "Numpad9", "NumpadSubtract",
        "Numpad4", "Numpad5", "Numpad6", "NumpadAdd", "Numpad1", "Numpad2", "Numpad3", "Numpad0", "NumpadDecimal", "",
        "Lang5", "IntlBackslash", "F11", "F12", "IntlRo", "Lang3", "Lang4", "Convert", "KanaMode", "NonConvert", "",
        "NumpadEnter", "ControlRight", "NumpadDivide", "PrintScreen", "AltRight", "", "Home", "ArrowUp", "PageUp", "ArrowLeft",
        "ArrowRight", "End", "ArrowDown", "PageDown", "Insert", "Delete", "", "AudioVolumeMute", "AudioVolumeDown",
        "AudioVolumeUp", "Power", "NumpadEqual", "", "Pause", "", "NumpadComma", "Lang1", "Lang2", "IntlYen", "MetaLeft",
        "MetaRight", "ContextMenu"};
    if (k < LOW.size()) return LOW[k];
    static constexpr std::array<std::string_view, 12> F{"F13", "F14", "F15", "F16", "F17", "F18",
                                                         "F19", "F20", "F21", "F22", "F23", "F24"};
    if (k >= 183 && k <= 194) return F[k - 183];
    return {};
}
#endif

cs::Modifiers modifiers(Qt::KeyboardModifiers m) {
    return {m.testFlag(Qt::ShiftModifier), m.testFlag(Qt::ControlModifier), m.testFlag(Qt::AltModifier),
            m.testFlag(Qt::MetaModifier)};
}

std::optional<cs::MouseButton> mouse_button(Qt::MouseButton b) {
    switch (b) {
    case Qt::LeftButton: return cs::MouseButton::Left;
    case Qt::RightButton: return cs::MouseButton::Right;
    case Qt::MiddleButton: return cs::MouseButton::Middle;
    case Qt::BackButton: return cs::MouseButton::Back;
    case Qt::ForwardButton: return cs::MouseButton::Forward;
    default: return std::nullopt;
    }
}

std::vector<cs::Encoding> accepted() {
    std::vector<cs::Encoding> out;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    out.push_back(cs::Encoding::H264);
#endif
    out.insert(out.end(), surfaces::STILL_ENCODINGS.begin(), surfaces::STILL_ENCODINGS.end());
    return out;
}

QString latency_text(const std::optional<LatencyMeter::Reading>& r) {
    if (!r) return QStringLiteral("Latency -- ms");
    return QStringLiteral("Latency %1 ms, p95 %2 ms").arg((r->median_us + 999) / 1000).arg((r->p95_us + 999) / 1000);
}

// The codec and its encoder for video, the encoding alone for frames passed on as made.
QString stream_text(const cs::StreamInfo& s) {
    const auto encoding = qs(surfaces::proto::encoding_name(s.encoding));
    if (!surfaces::proto::is_video(s.encoding) || s.encoder.empty()) return encoding;
    return QStringLiteral("%1 \u00b7 %2 \u00b7 %3").arg(encoding, qs(s.encoder), s.hardware ? "hardware" : "software");
}

docs::Color rgba(Role role) {
    const QColor c = theme().color(role);
    return {{static_cast<std::uint8_t>(c.red()), static_cast<std::uint8_t>(c.green()), static_cast<std::uint8_t>(c.blue()),
             static_cast<std::uint8_t>(c.alpha())}};
}

docs::RenderOpts render_opts() {
    docs::RenderOpts o;
    o.palette = {rgba(Role::card), rgba(Role::text), rgba(Role::text3), rgba(Role::line), rgba(Role::hover), rgba(Role::text2)};
    return o;
}

} // namespace

std::string w3c_key(int qt_key, std::string_view text) {
    for (const auto& n : NAMED)
        if (n.qt == qt_key) return std::string(n.w3c);
    if (qt_key >= Qt::Key_F1 && qt_key <= Qt::Key_F35) return "F" + std::to_string(qt_key - Qt::Key_F1 + 1);
    if (!text.empty() && !has_control(text)) return std::string(text);
    // Chords (Ctrl+C) type a control character: the key is the character without it.
    if (qt_key > 0x20 && qt_key < 0x7f) return std::string(1, static_cast<char>(std::tolower(qt_key)));
    if (qt_key > 0x7f && qt_key < 0x800) // a Latin-1 key, as UTF-8
        return {static_cast<char>(0xc0 | (qt_key >> 6)), static_cast<char>(0x80 | (qt_key & 0x3f))};
    return "Unidentified";
}

std::string w3c_code(std::uint32_t native_scan_code) {
#if defined(__linux__)
    // X11 and XWayland key codes are evdev codes plus 8.
    if (native_scan_code >= 8)
        if (auto c = evdev_code(native_scan_code - 8); !c.empty()) return std::string(c);
#else
    (void)native_scan_code;
#endif
    return "Unidentified";
}

// ---- latency ---------------------------------------------------------------------------------

void LatencyMeter::input_sent(std::uint64_t seq, std::uint64_t sent_us) {
    pending_.emplace_back(seq, sent_us);
    if (pending_.size() > WINDOW * 4) pending_.pop_front();
}

void LatencyMeter::frame_shown(std::uint64_t input_seq, std::uint64_t now) {
    bool added = false;
    while (!pending_.empty() && pending_.front().first <= input_seq) {
        samples_.push_back(now > pending_.front().second ? now - pending_.front().second : 0);
        pending_.pop_front();
        if (samples_.size() > WINDOW) samples_.pop_front();
        added = true;
    }
    if (!added) return;
    std::vector<std::uint64_t> sorted(samples_.begin(), samples_.end());
    std::ranges::sort(sorted);
    const auto at = [&](double q) { return sorted[static_cast<std::size_t>(std::ceil(q * double(sorted.size()))) - 1]; };
    const auto p95 = at(0.95);
    reading_ = Reading{at(0.5), p95, p95 > BUDGET_US};
}

// ---- canvas ----------------------------------------------------------------------------------

PixelCanvas::PixelCanvas(SurfaceView& owner) : owner_(owner) {
    setAccessibleName(QStringLiteral("surface picture"));
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(1, 1);
}

std::optional<PixelCanvas::Placed> PixelCanvas::placed() const {
    const QSize s = picture.isNull() ? QSize(int(owner_.info_.width), int(owner_.info_.height)) : picture.size();
    if (s.isEmpty() || width() == 0 || height() == 0) return std::nullopt;
    const float scale = std::min(float(width()) / float(s.width()), float(height()) / float(s.height()));
    const QSizeF drawn(s.width() * scale, s.height() * scale);
    return Placed{QRectF(QPointF((width() - drawn.width()) / 2, (height() - drawn.height()) / 2), drawn), scale};
}

// The surface point under `at`; none over the bars unless `clamp` pins it to the edge (drags).
std::optional<QPointF> PixelCanvas::to_surface(QPointF at, bool clamp) const {
    const auto p = placed();
    if (!p) return std::nullopt;
    if (!clamp && !p->rect.contains(at)) return std::nullopt;
    const QPointF local = (at - p->rect.topLeft()) / p->scale;
    const QSizeF size = p->rect.size() / p->scale;
    return QPointF(std::clamp(local.x(), 0.0, size.width()), std::clamp(local.y(), 0.0, size.height()));
}

void PixelCanvas::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.setRenderHint(QPainter::Antialiasing);
    if (auto placed = this->placed(); placed && !picture.isNull() && owner_.last_seq_) p.drawImage(placed->rect, picture);
    if (!cursor_) return;
    // A ring around the tip, filled while a button is held, and an arrow pointer.
    const auto& t = theme();
    const float line = float(t.size(Size::xs)) / 2.0F, radius = float(t.size(Size::m));
    const QPointF tip = *cursor_;
    if (held_ > 0) {
        p.setPen(Qt::NoPen);
        p.setBrush(t.color(Role::cursor_ring, Alpha::tint));
        p.drawEllipse(tip, radius, radius);
    }
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(t.color(Role::cursor_ring, Alpha::muted), line));
    p.drawEllipse(tip, radius, radius);
    static constexpr std::array<std::pair<float, float>, 6> OUTLINE{
        {{0.0F, 16.0F}, {4.5F, 12.0F}, {7.5F, 18.5F}, {10.0F, 17.5F}, {7.0F, 11.0F}, {12.0F, 11.0F}}};
    QPainterPath arrow(tip);
    for (const auto& [x, y] : OUTLINE) arrow.lineTo(tip.x() + x, tip.y() + y);
    arrow.closeSubpath();
    p.fillPath(arrow, t.color(Role::text));
    p.strokePath(arrow, QPen(t.color(Role::ground), line / 2.0F));
}

void PixelCanvas::resizeEvent(QResizeEvent*) {
    if (width() > 0 && height() > 0) owner_.send(in::Resize{std::uint32_t(width()), std::uint32_t(height())}, false);
}

void PixelCanvas::mouseMoveEvent(QMouseEvent* e) {
    const auto at = to_surface(e->position(), held_ > 0);
    cursor_ = at ? std::optional(e->position()) : std::nullopt;
    // The pointer is drawn here; the system one would double it.
    setCursor(cursor_ ? Qt::BlankCursor : Qt::ArrowCursor);
    if (at) owner_.send(in::MouseMove{float(at->x()), float(at->y())}, false);
    update();
}

void PixelCanvas::leaveEvent(QEvent*) {
    if (held_ > 0) return;
    cursor_.reset();
    update();
}

void PixelCanvas::button(QMouseEvent* e, bool pressed) {
    const auto b = mouse_button(e->button());
    if (!b) return;
    e->accept();
    focused = focused || pressed;
    const auto at = to_surface(e->position(), !pressed);
    if (!at || (!pressed && held_ == 0)) return;
    held_ += pressed ? 1 : -1;
    owner_.send(in::MouseButton{float(at->x()), float(at->y()), *b, pressed, modifiers(e->modifiers())}, pressed);
    update();
}

void PixelCanvas::mousePressEvent(QMouseEvent* e) { button(e, true); }
void PixelCanvas::mouseReleaseEvent(QMouseEvent* e) { button(e, false); }

void PixelCanvas::wheelEvent(QWheelEvent* e) {
    const auto p = placed();
    const auto at = to_surface(e->position(), false);
    if (!p || !at) return;
    e->accept();
    // Qt reports wheel up as positive; positive `dy` scrolls the content down.
    QPointF d = -QPointF(e->angleDelta()) / 120.0 * LINE_PX;
    if (!e->pixelDelta().isNull()) d = -QPointF(e->pixelDelta());
    owner_.send(in::Scroll{float(at->x()), float(at->y()), float(d.x()) / p->scale, float(d.y()) / p->scale,
                           modifiers(e->modifiers())},
                true);
}

// Typing goes as committed text with its release dropped; keys that type nothing (arrows, Enter,
// chords with Ctrl, Alt or Meta) go as keys, their releases following even after the modifier.
void PixelCanvas::key(QKeyEvent* e, bool pressed) {
    if (!focused) return e->ignore();
    e->accept();
    const QByteArray bytes = e->text().toUtf8();
    const std::string text(bytes.constData(), std::size_t(bytes.size()));
    const auto mods = modifiers(e->modifiers());
    const std::string code = w3c_code(e->nativeScanCode());
    if (pressed) {
        if (!text.empty() && !mods.ctrl && !mods.alt && !mods.meta && !has_control(text))
            return owner_.send(in::Text{text}, true);
        if (std::ranges::find(held_keys_, code) == held_keys_.end()) held_keys_.push_back(code);
    } else {
        auto it = std::ranges::find(held_keys_, code);
        if (it == held_keys_.end()) return;
        held_keys_.erase(it);
    }
    owner_.send(in::Key{w3c_key(e->key(), text), code, pressed, mods}, pressed);
}

void PixelCanvas::focusOutEvent(QFocusEvent* e) {
    QWidget::focusOutEvent(e);
    // A click landed outside the surface.
    if (e->reason() == Qt::MouseFocusReason) focused = false;
}

// ---- view ------------------------------------------------------------------------------------

// Inputs go out one at a time, in order.
struct SurfaceView::Outbox {
    std::mutex mutex;
    std::deque<cs::InputEvent> queue;
    bool running = false;
};

struct SurfaceView::Pages {
    std::unique_ptr<docs::Paged> paged; // null for an image
    QImage image;
    std::vector<QSizeF> sizes; // at zoom 1
    std::vector<QLabel*> labels;
    std::vector<float> zoom; // what each label was drawn at; 0 for none
};

#ifdef LOA_SURFACES_REMOTE_VIDEO
struct SurfaceView::VideoDecoder {
    surfaces::video::VideoDecoder decoder;
};
#else
struct SurfaceView::VideoDecoder {};
#endif

SurfaceView::SurfaceView(std::shared_ptr<cs::Surface> surface, docs::Fonts fonts, QWidget* parent)
    : QWidget(parent), surface_(std::move(surface)), info_(surface_->info()), fonts_(std::move(fonts)),
      outbox_(std::make_shared<Outbox>()), video_(std::make_unique<VideoDecoder>()) {
    setAccessibleName(qs(info_.name));
    auto* col = column(this, Size::xs, Size::xs);
    col->setContentsMargins(0, 0, 0, 0);
    auto* header = new QHBoxLayout;
    header->addWidget(label(qs(info_.name), "label"));
    notice_ = label({}, "caption", "danger");
    notice_->setWordWrap(true);
    notice_->hide();
    header->addWidget(notice_, 1);
    col->addLayout(header);
    if (info_.mode == cs::SurfaceMode::Pixel) {
        stream_ = label({}, "caption", "muted");
        latency_ = label({}, "caption", "muted");
        header->addWidget(stream_);
        header->addWidget(latency_);
        canvas_ = new PixelCanvas(*this);
        col->addWidget(canvas_, 1);
        open_pixels();
    } else {
        header->addWidget(icon_button(Icon::Minimize, QStringLiteral("Zoom out"), [this] { zoom(1 / ZOOM_STEP); }));
        zoom_label_ = button(QStringLiteral("100%"), "ghost", [this] { zoom(0); });
        zoom_label_->setToolTip(QStringLiteral("Actual size"));
        header->addWidget(zoom_label_);
        header->addWidget(icon_button(Icon::Maximize, QStringLiteral("Zoom in"), [this] { zoom(ZOOM_STEP); }));
        auto* content = new QWidget;
        page_column_ = column(content, Size::s, Size::s);
        page_column_->setContentsMargins(0, 0, 0, 0);
        page_column_->addWidget(label(QStringLiteral("Loading"), "caption", "muted"), 0, Qt::AlignCenter);
        scroll_ = scroller(content);
        scroll_->setAccessibleName(QStringLiteral("document pages"));
        scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded); // pages wider than the pane scroll sideways
        connect(scroll_->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { refresh_pages(); });
        col->addWidget(scroll_, 1);
        async(this, [surface = surface_] { return surface->document(); }, [this](cs::Result<cs::Document> d) { open_document(std::move(d)); });
    }
    refresh_header();
}

SurfaceView::~SurfaceView() { gone_->store(true); }

namespace {

// Polls often enough to notice the view going.
constexpr std::chrono::milliseconds PUMP_POLL{250};

// Feeds `rx`'s frames to the view on its own thread until the surface or the view goes.
void pump(std::shared_ptr<cs::FrameReceiver> rx, std::shared_ptr<std::atomic<bool>> gone, QPointer<SurfaceView> view,
          std::function<void(SurfaceView&)> lag, std::function<void(SurfaceView&, std::shared_ptr<const cs::Frame>)> show) {
    std::thread([rx = std::move(rx), gone = std::move(gone), view, lag = std::move(lag), show = std::move(show)] {
        while (!gone->load()) {
            auto next = rx->recv(PUMP_POLL);
            if (next && !*next) continue;
            if (rx->take_lagged() > 0) post(view.data(), [view, lag] { lag(*view); });
            post(view.data(), [view, show, f = next ? *next : nullptr] { show(*view, f); });
            if (!next) return;
        }
    }).detach();
}

// Sends the queued input in order on the thread pool, reporting failures to the view.
void drain(std::shared_ptr<cs::Surface> surface, QPointer<SurfaceView> view, std::function<std::optional<cs::InputEvent>()> pop,
           std::function<void(std::string)> failed) {
    QThreadPool::globalInstance()->start([surface = std::move(surface), view, pop = std::move(pop), failed = std::move(failed)] {
        while (auto event = pop()) {
            auto sent = surface->input(std::move(*event));
            if (!sent) post(view.data(), [failed, m = sent.error().msg] { failed(m); });
        }
    });
}

} // namespace

void SurfaceView::open_pixels() {
    auto frames = surface_->frames();
    if (!frames) return set_notice(qs(frames.error().msg));
    pump(
                 std::move(*frames), gone_, QPointer<SurfaceView>(this), [](SurfaceView& v) { v.lagged(); },
                 [](SurfaceView& v, std::shared_ptr<const cs::Frame> f) {
                     if (f) return v.frame(*f);
                     v.closed_ = true;
                     v.set_notice(QStringLiteral("The surface closed"));
                 });
    keyframe();
    negotiate(accepted());
}

void SurfaceView::send(cs::Input input, bool measured) {
    if (info_.mode != cs::SurfaceMode::Pixel) return;
    const std::uint64_t seq = next_seq_++, sent = now_us();
    if (measured) meter_.input_sent(seq, sent);
    {
        std::scoped_lock lock(outbox_->mutex);
        outbox_->queue.push_back(cs::InputEvent{seq, sent, std::move(input)});
        if (std::exchange(outbox_->running, true)) return;
    }
    auto pop = [box = outbox_]() -> std::optional<cs::InputEvent> {
        std::scoped_lock lock(box->mutex);
        if (box->queue.empty()) {
            box->running = false;
            return std::nullopt;
        }
        auto e = std::move(box->queue.front());
        box->queue.pop_front();
        return e;
    };
    QPointer<SurfaceView> self(this);
    drain(surface_, self, std::move(pop), [self](const std::string& m) {
        if (self) self->set_notice(qs(m));
    });
}

void SurfaceView::keyframe() {
    async(this, [surface = surface_] { return surface->request_keyframe(); }, [this](cs::Result<> r) {
        if (!r) set_notice(qs(r.error().msg));
    });
}

void SurfaceView::negotiate(std::vector<cs::Encoding> encodings) {
    async(this, [surface = surface_, encodings = std::move(encodings)] { return surface->negotiate(encodings); },
          [this](cs::Result<std::optional<cs::StreamInfo>> r) {
        if (!r) return set_notice(qs(r.error().msg));
        stream_info_ = r->has_value() ? *r : surface_->stream();
        refresh_header();
    });
}

void SurfaceView::frame(const cs::Frame& f) {
    if (last_seq_ && f.seq <= *last_seq_) return;
    const bool video = surfaces::proto::is_video(f.encoding);
    const auto codecs = accepted();
    if (std::ranges::find(codecs, f.encoding) == codecs.end()) {
        const auto name = qs(surfaces::proto::encoding_name(f.encoding));
        set_notice(name + QStringLiteral(" video can't be shown here, asked for PNG, JPEG or RGBA"));
        if (std::exchange(asked_still_, f.encoding) == f.encoding) return;
        std::vector<cs::Encoding> still(surfaces::STILL_ENCODINGS.begin(), surfaces::STILL_ENCODINGS.end());
        QStringList shows;
        for (auto e : still) shows << qs(surfaces::proto::encoding_name(e));
        notify(QStringLiteral("%1 streams %2, which the renderer can't show (it shows %3)")
                   .arg(qs(info_.uri.as_str()), name, shows.join(QStringLiteral(", "))));
        return negotiate(std::move(still));
    }
    if (video && awaiting_keyframe_ && !f.keyframe) return;
    auto& pic = canvas_->picture;
    if (pic.width() != int(f.width) || pic.height() != int(f.height)) {
        if (!surfaces::rgba_len(f.width, f.height))
            return set_notice(QStringLiteral("a %1x%2 frame is too large").arg(f.width).arg(f.height));
        pic = QImage(int(f.width), int(f.height), QImage::Format_RGBA8888);
        pic.fill(Qt::transparent);
        if (f.region != cs::Rect{0, 0, f.width, f.height} && !f.keyframe) keyframe();
    }
    if (!decode(f)) return;
    last_seq_ = f.seq;
    last_encoding_ = f.encoding;
    awaiting_keyframe_ = false;
    canvas_->update();
}

// Applies `f` onto the picture; false when it failed (video then waits for a keyframe).
bool SurfaceView::decode(const cs::Frame& f) {
    auto& pic = canvas_->picture;
    std::span<std::uint8_t> out(pic.bits(), std::size_t(pic.sizeInBytes()));
    std::optional<std::string> error;
    bool shown = true;
#ifdef LOA_SURFACES_REMOTE_VIDEO
    if (f.encoding == cs::Encoding::H264) {
        auto decoded = video_->decoder.decode(f, out);
        if (decoded) shown = *decoded;
        else error = "video decoder: " + decoded.error().msg;
    } else
#endif
        if (auto applied = surfaces::apply_still(out, f.width, f.height, f); !applied) {
        error = applied.error().msg;
    }
    if (error) {
        set_notice(qs(*error));
        if (surfaces::proto::is_video(f.encoding)) {
#ifdef LOA_SURFACES_REMOTE_VIDEO
            video_->decoder.reset();
#endif
            awaiting_keyframe_ = true;
            keyframe();
        }
        return false;
    }
    if (shown) {
        meter_.frame_shown(f.input_seq, now_us());
        if (!closed_) set_notice(std::nullopt);
        refresh_header();
    }
    return true;
}

void SurfaceView::lagged() {
    if (last_encoding_ && surfaces::proto::is_video(*last_encoding_)) {
        awaiting_keyframe_ = true;
#ifdef LOA_SURFACES_REMOTE_VIDEO
        video_->decoder.reset();
#endif
    }
    keyframe();
}

void SurfaceView::set_notice(std::optional<QString> text) {
    notice_->setVisible(text.has_value());
    notice_->setText(text.value_or(QString()));
}

void SurfaceView::refresh_header() {
    if (zoom_label_) zoom_label_->setText(QStringLiteral("%1%").arg(std::lround(zoom_ * 100)));
    if (!stream_) return;
    auto info = stream_info_;
    if (!info && last_encoding_) info = cs::StreamInfo{*last_encoding_, {}, false};
    stream_->setVisible(info.has_value());
    if (info) stream_->setText(stream_text(*info));
    const auto& reading = meter_.reading();
    latency_->setText(latency_text(reading));
    ui::style(latency_, "tone", reading && reading->warning ? "warn" : "muted");
}

// ---- documents -------------------------------------------------------------------------------

void SurfaceView::open_document(cs::Result<cs::Document> document) {
    clear(page_column_);
    auto pages = std::make_unique<Pages>();
    std::optional<std::string> error;
    if (!document) {
        error = document.error().msg;
    } else if (document->mime.starts_with("image/")) {
        pages->image = QImage::fromData(document->data.data(), qsizetype(document->data.size()));
        if (pages->image.isNull()) error = "can't decode " + document->mime;
        else pages->sizes.emplace_back(pages->image.size());
    } else {
        auto format = docs::from_mime(document->mime);
        if (!format) format = docs::sniff(document->data);
        auto paged = format ? docs::open_pages(*format, document->data)
                            : Result<std::unique_ptr<docs::Paged>>(fail(Errc::parse, "no viewer for " + document->mime));
        if (!paged) error = paged.error().msg;
        else pages->paged = std::move(*paged);
        for (std::size_t i = 0; !error && pages->paged && i < pages->paged->page_count(); ++i) {
            auto size = pages->paged->page_size(i);
            if (!size) error = size.error().msg;
            else pages->sizes.emplace_back(size->width, size->height);
        }
    }
    if (error) {
        set_notice(qs(*error));
        page_column_->addWidget(label(qs(*error), "caption", "danger"), 0, Qt::AlignCenter);
        return;
    }
    for (std::size_t i = 0; i < pages->sizes.size(); ++i) {
        auto* page = new QLabel;
        page->setAccessibleName(QStringLiteral("page %1").arg(i + 1));
        look(page, "card");
        page_column_->addWidget(page, 0, Qt::AlignHCenter);
        pages->labels.push_back(page);
        pages->zoom.push_back(0);
    }
    page_column_->addStretch();
    pages_ = std::move(pages);
    zoom(1);
}

// Multiplies the zoom by `factor`; 0 resets it.
void SurfaceView::zoom(float factor) {
    zoom_ = factor == 0 ? 1.0F : std::clamp(zoom_ * factor, MIN_ZOOM, MAX_ZOOM);
    refresh_header();
    if (!pages_) return;
    for (std::size_t i = 0; i < pages_->labels.size(); ++i) pages_->labels[i]->setFixedSize((pages_->sizes[i] * zoom_).toSize());
    refresh_pages();
}

// Draws the pages in view and one viewport ahead each way at the zoom; drops those far away.
void SurfaceView::refresh_pages() {
    if (!pages_ || !scroll_) return;
    const int top = scroll_->verticalScrollBar()->value(), height = scroll_->viewport()->height();
    const QRect near(0, top - height, 1, height * 3), keep(0, top - height * 3, 1, height * 7);
    const float dpr = float(devicePixelRatioF());
    for (std::size_t i = 0; i < pages_->labels.size(); ++i) {
        auto* page = pages_->labels[i];
        const int y = page->y(), bottom = y + page->height();
        if (bottom < keep.top() || y > keep.bottom()) {
            page->clear();
            pages_->zoom[i] = 0;
            continue;
        }
        if (bottom < near.top() || y > near.bottom() || pages_->zoom[i] == zoom_) continue;
        QImage image;
        if (!pages_->paged) {
            image = pages_->image.scaled(page->size() * dpr, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        } else {
            auto drawn = pages_->paged->render(i, zoom_ * dpr, fonts_, render_opts());
            if (!drawn) return set_notice(qs(drawn.error().msg));
            image = QImage(drawn->data.data(), int(drawn->width), int(drawn->height), qsizetype(drawn->width) * 4,
                           QImage::Format_RGBA8888)
                        .copy();
        }
        image.setDevicePixelRatio(dpr);
        page->setPixmap(QPixmap::fromImage(std::move(image)));
        pages_->zoom[i] = zoom_;
    }
}

} // namespace loa::ui
