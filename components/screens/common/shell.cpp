#include "screens/extra.hpp"

namespace screens {

ui::Shell shell()
{
    ui::Shell s;
    s.quick_panel = quick_panel;
    s.home_first_page = home_first_page;
    s.build_standby = build_standby;
    s.build_power_off = build_power_off;
    return s;
}

} // namespace screens
