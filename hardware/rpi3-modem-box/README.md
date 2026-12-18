# Wall box: Raspberry Pi 3B/3B+ + modem HAT (A7670E) + SMA antennas

Parametric OpenSCAD design (`box.scad`) with ready STLs (`box-base.stl`, `box-lid.stl`). About 94 x 78 x 46 mm.

- Base: 2 mm floor with 3 mm Pi standoffs (58 x 49 holes, M2.5 self tapping) and 7 mm free strips in front of and behind the board for the lid screw posts, four 2 mm ears (flat, as thick as the floor) on the front and back walls, port windows for the Pi 3B
  (USB x2 with a bar between them, Ethernet, SD, micro-USB power, HDMI, audio), two SMA holes (GPS, LTE) in the SD-end wall (the HAT's u.FL connectors are there) and a USB-C opening for the modem HAT in the front long side wall, next to the HDMI (`usbc_wall = "back"` or `"end"` for other walls). HDMI and micro-USB windows are sized for the cable plugs.
- Lid: four M3 screws in the corners, vent slots over the Pi.
- Print in PETG or ASA, 0.2 mm layers, no supports. Use SMA panel (bulkhead) pigtails: u.FL to SMA, thread 6.2-6.4 mm with a flat.

Values marked `CHECK` in `box.scad` (box height, USB-C position and height, SMA hole size) are estimates:
measure your HAT and adjust `usbc_y`, `usbc_z`, `sim_x` (SIM window in the front wall), `usbc_wall` ("end" or "back"), `ear_x`, `inner_h`, `sma_d` before printing. Use `part = "both"` to preview.
