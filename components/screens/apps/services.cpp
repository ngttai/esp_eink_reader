// Pages whose functions are not built: they need the vendor's servers (empty addresses in the published code) or a
// Bluetooth stack this firmware does not run yet. Each page says so.
#include "screens/extra.hpp"

namespace screens {
namespace {

using ui::Str;
constexpr int W = plat::SCREEN_W;
constexpr int H = plat::SCREEN_H;
constexpr int M = ui::MARGIN;

class Page : public ui::Screen {
public:
    Page(const char *title, Str body, Str action) : title_(title), body_(body), action_(action) {}
    Page(Str title, Str body, Str action) : id_(title), body_(body), action_(action) {}

    void build(lv_obj_t *root) override
    {
        notice_page(root, title_ != nullptr ? title_ : ui::tr(id_), ui::tr(body_));
        const Str body = body_;
        lv_obj_t *b = ui::button(root, ui::tr(action_), [body] {
            ui::dialog(ui::tr(body), ui::tr(Str::Ok), nullptr);
        });
        lv_obj_set_size(b, 360, 88);
        lv_obj_set_pos(b, (W - 360) / 2, H - 260);
        lv_obj_t *mark = ui::label(root, ui::tr(Str::NotBuilt), ui::font(25));
        lv_obj_set_width(mark, W - 2 * M);
        lv_obj_set_style_text_align(mark, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(mark, M, H - 120);
    }

private:
    const char *title_ = nullptr;
    Str id_ = Str::NotBuilt;
    Str body_;
    Str action_;
};

} // namespace

std::unique_ptr<ui::Screen> make_pager() { return std::make_unique<Page>(Str::PageTurner, Str::PagerBody, Str::FindDevices); }
std::unique_ptr<ui::Screen> make_cloud() { return std::make_unique<Page>(Str::CloudSync, Str::CloudBody, Str::SyncNow); }

} // namespace screens
