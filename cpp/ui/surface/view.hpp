#pragma once

// One open surface drawn in the Surfaces tab. Pixel surfaces stream frames onto a retained RGBA
// picture (still codecs, H.264 with LOA_SURFACES_REMOTE_VIDEO), letterboxed in the canvas; pointer,
// wheel and keys go back in surface pixels, stamped for the input-to-pixels latency meter.
// Document surfaces arrive once as a file and are rendered here, page by page, at a zoom.

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <QImage>
#include <QWidget>

#include "loa/contracts/surface.hpp"
#include "loa/surfaces/docs.hpp"

class QLabel;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

namespace loa::ui {

namespace cs = contracts::surface;
namespace docs = surfaces::docs;

// Input-to-pixels latency: each input's send time paired with the first frame whose `input_seq`
// covers it, over the last `WINDOW` samples.
class LatencyMeter {
  public:
    static constexpr std::size_t WINDOW = 100;
    static constexpr std::uint64_t BUDGET_US = 50'000;
    struct Reading {
        std::uint64_t median_us = 0, p95_us = 0;
        bool warning = false; // p95 past the budget
    };
    void input_sent(std::uint64_t seq, std::uint64_t sent_us);
    void frame_shown(std::uint64_t input_seq, std::uint64_t now_us);
    [[nodiscard]] const std::optional<Reading>& reading() const { return reading_; }

  private:
    std::deque<std::pair<std::uint64_t, std::uint64_t>> pending_; // (seq, sent_us)
    std::deque<std::uint64_t> samples_;
    std::optional<Reading> reading_;
};

// W3C `KeyboardEvent.key` of a Qt key with the text it produced; `.code` of a native scan code.
[[nodiscard]] std::string w3c_key(int qt_key, std::string_view text);
[[nodiscard]] std::string w3c_code(std::uint32_t native_scan_code);

class SurfaceView;

// The picture of a pixel surface with the locally drawn pointer; forwards input to its view.
class PixelCanvas : public QWidget {
  public:
    explicit PixelCanvas(SurfaceView& owner);
    QImage picture; // RGBA8888, the surface's size
    bool focused = false;

  protected:
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void leaveEvent(QEvent*) override;
    void mousePressEvent(QMouseEvent* e) override;
    void mouseReleaseEvent(QMouseEvent* e) override;
    void wheelEvent(QWheelEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override { key(e, true); }
    void keyReleaseEvent(QKeyEvent* e) override { key(e, false); }
    void focusOutEvent(QFocusEvent* e) override;
    bool focusNextPrevChild(bool) override { return !focused; }

  private:
    struct Placed {
        QRectF rect;
        float scale = 1;
    };
    [[nodiscard]] std::optional<Placed> placed() const;
    [[nodiscard]] std::optional<QPointF> to_surface(QPointF at, bool clamp) const;
    void button(QMouseEvent* e, bool pressed);
    void key(QKeyEvent* e, bool pressed);

    SurfaceView& owner_;
    std::optional<QPointF> cursor_; // panel coordinates while over the picture
    int held_ = 0;
    std::vector<std::string> held_keys_;
};

class SurfaceView : public QWidget {
  public:
    // `fonts` draw document pages.
    SurfaceView(std::shared_ptr<cs::Surface> surface, docs::Fonts fonts, QWidget* parent = nullptr);
    ~SurfaceView() override;

    [[nodiscard]] const cs::SurfaceInfo& info() const { return info_; }
    // Sends `input`, in order; `measured` ones feed the latency meter.
    void send(cs::Input input, bool measured);

  private:
    struct Outbox;
    struct Pages;
    friend class PixelCanvas;

    void open_pixels();
    void frame(const cs::Frame& frame);
    bool decode(const cs::Frame& frame);
    void lagged();
    void keyframe();
    void negotiate(std::vector<cs::Encoding> accepted);
    void open_document(cs::Result<cs::Document> document);
    void zoom(float factor);
    void refresh_pages();
    void set_notice(std::optional<QString> text);
    void refresh_header();

    std::shared_ptr<cs::Surface> surface_;
    cs::SurfaceInfo info_;
    docs::Fonts fonts_;
    QLabel* notice_;
    QLabel* stream_ = nullptr;
    QLabel* latency_ = nullptr;
    QPushButton* zoom_label_ = nullptr;
    PixelCanvas* canvas_ = nullptr;
    QScrollArea* scroll_ = nullptr;
    QVBoxLayout* page_column_ = nullptr;
    std::shared_ptr<Outbox> outbox_;
    // Set when the view goes: the frame pump thread stops.
    std::shared_ptr<std::atomic<bool>> gone_ = std::make_shared<std::atomic<bool>>(false);
    std::uint64_t next_seq_ = 1;
    LatencyMeter meter_;
    std::optional<std::uint64_t> last_seq_;
    std::optional<cs::Encoding> last_encoding_, asked_still_;
    std::optional<cs::StreamInfo> stream_info_;
    bool awaiting_keyframe_ = false, closed_ = false;
    struct VideoDecoder;
    std::unique_ptr<VideoDecoder> video_;
    std::unique_ptr<Pages> pages_;
    float zoom_ = 1;
};

} // namespace loa::ui
