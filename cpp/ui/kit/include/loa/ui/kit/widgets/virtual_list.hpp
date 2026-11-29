#pragma once

// A Qt scroll area that paints only the visible window of a virtual list; the Qt-free height
// and scroll math is `heights.hpp`.

#include <cstddef>
#include <functional>
#include <optional>

#include "loa/ui/kit/widgets/heights.hpp"

#include <QAbstractScrollArea>

class QPainter;
class QRect;

namespace loa::ui::kit::widgets {

// A vertical list that paints only the rows in view. Rows are drawn by `paint_row` and sized by
// `heights()`; clicks report the row index.
class VirtualList : public QAbstractScrollArea {
  public:
    using PaintRow = std::function<void(QPainter&, std::size_t index, const QRect& rect)>;
    using RowClicked = std::function<void(std::size_t index)>;

    explicit VirtualList(QWidget* parent = nullptr);

    [[nodiscard]] Heights& heights() { return heights_; }
    [[nodiscard]] const Heights& heights() const { return heights_; }
    void set_paint_row(PaintRow f) { paint_row_ = std::move(f); }
    void set_row_clicked(RowClicked f) { row_clicked_ = std::move(f); }
    void set_overscan(float px) { overscan_ = px; }

    // Call after changing `heights()`.
    void refresh();
    // Scrolls just enough to show row `index`.
    void scroll_to(std::size_t index);
    // The rows painted at the current scroll position.
    [[nodiscard]] Range visible() const;

  protected:
    void paintEvent(QPaintEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;

  private:
    Heights heights_;
    PaintRow paint_row_;
    RowClicked row_clicked_;
    float overscan_ = 0;
};

} // namespace loa::ui::kit::widgets
