One folder per screen. Screens use `ui`, `services` and the `plat::` interface; they never call drivers.
`common/shell.cpp` hands `ui` the pages it shows by itself.
