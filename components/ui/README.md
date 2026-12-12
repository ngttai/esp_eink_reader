UI core on LVGL: screen stack, refresh gating, keys, gestures, standby, settings, fonts, strings (`app.cpp`,
`strings.cpp`); shared widgets (`widgets.cpp`: status bar, header, button, pager, dialog, toast, front light panel);
pictures decoded into LVGL buffers (`image.cpp`). Everything is declared in `include/ui/`. `assets/` holds the LVGL
fonts and icons ([sources](assets/SOURCE.md)).

`ui` does not depend on `screens`: the pages it shows by itself (quick panel, standby, power-off picture) come in
through `ui::Shell` at `ui::start()`.
