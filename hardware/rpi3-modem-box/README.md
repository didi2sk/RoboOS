# Wall box: Raspberry Pi 3B/3B+ + modem HAT (A7670E) + SMA antennas

Parametric OpenSCAD design (`box.scad`) with ready STLs (`box-base.stl`, `box-lid.stl`). About 94 x 65 x 46 mm.

- Base: floor with Pi standoffs (58 x 49 holes, M2.5 self tapping), two wall ears with screw holes, port windows for the Pi 3B
  (USB x2, Ethernet, SD, micro-USB power, HDMI, audio), two SMA holes (GPS, LTE) and a USB-C opening for the modem HAT in the top long wall.
- Lid: four M3 screws in the corners, vent slots over the Pi, a window for the modem LEDs / SIM.
- Print in PETG or ASA, 0.2 mm layers, no supports. Use SMA panel (bulkhead) pigtails: u.FL to SMA, thread 6.2-6.4 mm with a flat.

Values marked `CHECK` in `box.scad` (box height, USB-C position and height, SMA hole size, LED/SIM window) are estimates:
measure your HAT and adjust `usbc_x`, `usbc_z`, `inner_h`, `sma_d` before printing. Use `part = "both"` to preview.
