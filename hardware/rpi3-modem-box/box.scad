// RoboOS wall box: Raspberry Pi 3B/3B+ + 40-pin modem HAT (A7670E) + 2 x SMA panel connectors (GPS, LTE)
// Print: base (part="base") and lid (part="lid") separately, PETG or ASA, 0.2 mm layer, no supports.
// Open in OpenSCAD, set part below, F6, export STL.  Everything in mm.  Check the values marked CHECK on your parts.
part = "both";            // "base" | "lid" | "both" (preview)

wall   = 2.4;
gap    = 0.5;             // print clearance around the Pi board - the Pi sits tight against the walls with its connectors
pi_w   = 85;  pi_d = 56;  // Pi 3B board
hole_x = 58;  hole_y = 49; // mounting holes (from the SD end / the bottom edge, 3.5 mm in)
floor_t = 2;              // floor thickness
stand_h = 3;              // standoff height above the floor (Pi solder points need ~2 mm; 2-3 mm is enough)
stand  = floor_t + stand_h;  // z of the underside of the Pi PCB
pad_usb = 3;              // extra length at the USB / Ethernet end
pad_sd = 5;               // extra length at the SD-card end (the USB/Ethernet end stays tight against the Pi)
pad_back = 7;             // extra strip behind the Pi (GPIO side, no connectors there)
inner_h = 25;             // free height above the floor (Pi 1.4 + header 8.5 + HAT + antenna cable room)  CHECK
ix = pi_w + 2*gap + pad_sd + pad_usb;  iy = pi_d + 2*gap + pad_back;
ox = ix + 2*wall;   oy = iy + 2*wall;
pcb_top = stand + 1.4;    // z of the Pi PCB top
sma_d  = 6.5;             // SMA panel connector thread hole (typical 6.2-6.4 + flat)  CHECK
sma_y  = [4, 19];        // SMA holes in the SD-end wall (GPS, LTE) - the u.FL connectors of the HAT are at that end (photo)
sma_z  = 21;
ear_hole = 4.5;
ear_len = 16;              // how far the wall ears stick out; the screw hole is in the middle of that
ear_t = floor_t + 0.6;   // ear thickness (feet with the screw holes), 0.6 mm thicker than the floor
ear_x = 22;               // the two ears sit on the back wall, this far from the left / right end
usbc_y = 40;              // modem USB-C: position along the USB/Ethernet end wall from the micro-USB side (photo: next to the HAT audio jack)  CHECK
usbc_z = 21;              // centre height above the floor (HAT PCB top ~16.5 + half the connector)  CHECK
usbc_w = 15;  usbc_h = 9;     // opening for a normal USB-C plug (body ~12 x 6.5, with a strain relief up to ~14 x 8)
usbc_wall = "front";      // "front" = long side with the micro-USB / HDMI (usbc_x), "back" = the opposite long side (usbc_x), "end" = USB/Ethernet end wall (usbc_y)
usbc_x = 55;              // used with usbc_wall = "back": position from the SD end
$fn = 40;

module rrect(x, y, h, r=3) { hull() for (i=[r, x-r], j=[r, y-r]) translate([i, j, 0]) cylinder(r=r, h=h); }

// position of the Pi board origin (SD end = x 0, micro-USB side = y 0) inside the box
// HDMI type A outline (flat top, the two bottom corners cut at 45 deg) - the port is 14.5 x 5.5, the plug body ~ 21 x 11 so the opening has some play
hdmi_w = 16; hdmi_h = 7.5; hdmi_c = 3.5;
micro_w = 11.0; micro_h = 3.5; micro_c = 2.2;   // micro-B port is ~ 8 x 3, the plug body ~ 11 x 7
module hdmi_shape(w, h, c) polygon([[-w/2 + c, 0], [w/2 - c, 0], [w/2, c], [w/2, h], [-w/2, h], [-w/2, c]]);

module at_pi() translate([wall + gap + pad_sd, wall + gap, 0]) children();

// lid screws (M3): four bosses on the OUTSIDE of the front and back walls, full wall height
fb_x = 4.2;  fb_y = -1;                 // front boss centre (y < 0 = half outside the wall)
back_y = oy - fb_y;                     // back bosses mirror the front ones (half outside the back wall)
screws_back  = [[fb_x, back_y], [ox - fb_x, back_y]];
screws_front = [[fb_x, fb_y], [ox - fb_x, fb_y]];
screws = concat(screws_back, screws_front);

module cut_x(y0, w, z0, h, side)   // window through the left (side=0) or right (side=1) wall
{ translate([side ? ox - wall - 0.1 : -0.1, y0 - w/2, z0]) cube([wall + 0.2 + (side ? 0 : 0), w, h]); }

module base() {
    difference() {
        union() {
            rrect(ox, oy, floor_t);                           // floor
            difference() { rrect(ox, oy, stand + inner_h);    // walls
                translate([wall, wall, floor_t]) rrect(ix, iy, stand + inner_h, 1.5); }
            // standoffs
            at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, 0]) cylinder(d=6, h=stand);
            // lid screw posts in the corners (M3)
            for (p=screws) translate([p[0], p[1], 0]) cylinder(d=6, h=stand+inner_h);
            // wall ears (screw holes)
            for (x=[ear_x, ox - ear_x], sd=[0, 1]) translate([x, sd ? oy : 0, 0]) mirror([0, sd ? 0 : 1, 0]) difference() {   // ears on the front and the back wall
                hull() { translate([0, ear_len - 7, 0]) cylinder(d=14, h=ear_t); translate([0, -3, 0]) cylinder(d=14, h=ear_t); }
                translate([-10, -20, -1]) cube([20, 20 - wall, ear_t + 2]);   // nothing of the ear inside the box
            }
        }
        // Pi standoff screw pilot holes (M2.5 self tapping)
        at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, -0.1]) { cylinder(d=2.7, h=stand + 1); cylinder(d1=5.2, d2=2.7, h=1.6); }   // through the floor: M2.5 screw from below, head countersunk
        // lid screw pilot holes (M3)
        for (p=screws) translate([p[0], p[1], 4]) cylinder(d=2.6, h=stand+inner_h);
        // ear holes (screw head 8 mm countersunk)
        for (x=[ear_x, ox - ear_x], y=[-ear_len/2, oy + ear_len/2]) translate([x, y, -0.1]) { cylinder(d=ear_hole, h=ear_t + 1); translate([0, 0, 0.5]) cylinder(d1=ear_hole, d2=8.2, h=1.6); translate([0, 0, 2.1]) cylinder(d=8.2, h=1); }
        // keyhole slots in the floor for two screws (hang on the wall first)
        for (j=[oy*0.28, oy*0.72]) translate([ox/2, j, -0.1]) hull() { cylinder(d=4.5, h=4); translate([0, 0, 0]) cylinder(d=4.5, h=4); }
        // ---- port windows (Pi 3B layout) ----
        at_pi() {
            // USB x2 + Ethernet on the right short wall (x = 85); the two bars between the windows are 1 mm narrower than before, same centres (20.125, 38)
            translate([pi_w - 1, 20.625, pcb_top - 0.5]) cube([wall + gap + 2 + pad_usb, 37.5 - 20.625, 16.5]);   // USB stack 1
            translate([pi_w - 1, 38.5, pcb_top - 0.5]) cube([wall + gap + 2 + pad_usb, 54.2 - 38.5, 16.5]);   // USB stack 2
            translate([pi_w - 1, 10.25 - 8.2, pcb_top - 0.5]) cube([wall + gap + 2 + pad_usb, 19.625 - 2.05, 14]);   // Ethernet
            // SD card on the left short wall
            translate([-wall - gap - 1 - pad_sd, 28 - 9.5, -0.1]) cube([wall + gap + 2, 19, stand + 3.6]);   // through the wall and the floor
            translate([-wall - gap - 1 - pad_sd, 28 - 9.5, -0.1]) cube([wall + gap + 1 + wall + 3, 19, floor_t + 0.2]);   // plus a 3 mm notch into the floor inside the wall   // open down to the floor, 5 mm wider than the card slot so the card can be handled
            // micro-USB power, HDMI, audio on the bottom long wall (y = 0)
            translate([10.6, 1, pcb_top - 0.5]) rotate([90, 0, 0]) linear_extrude(wall + gap + 2) hdmi_shape(micro_w, micro_h, micro_c);   // micro-USB plug opening (trapezoid, cut bottom corners)
            translate([32, 1, pcb_top - 0.5]) rotate([90, 0, 0]) linear_extrude(wall + gap + 2) hdmi_shape(hdmi_w, hdmi_h, hdmi_c);   // HDMI plug opening
            translate([53.5, -wall - gap - 1, pcb_top + 3]) rotate([-90, 0, 0]) cylinder(d=7, h=wall + gap + 2);
        }
        // USB-C cable opening for the modem HAT (plug body + strain relief must pass)
        if (usbc_wall == "end")
            at_pi() translate([pi_w - 1, usbc_y, usbc_z]) rotate([0, 90, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([0, d, 0]) cylinder(d=usbc_h, h=wall + gap + 2 + pad_usb);
        else if (usbc_wall == "front")
            at_pi() translate([usbc_x, -wall - gap - 1, usbc_z]) rotate([-90, 0, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([d, 0, 0]) cylinder(d=usbc_h, h=wall + gap + 2);
        else
            at_pi() translate([usbc_x, pi_d + gap + pad_back - 1, usbc_z]) rotate([-90, 0, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([d, 0, 0]) cylinder(d=usbc_h, h=wall + gap + 2);
        // SMA holes (GPS, LTE) in the SD-end wall, vertical oval
        for (y=sma_y) translate([-0.1, wall + gap + y, sma_z]) rotate([0, 90, 0]) {
            hull() for (d=[-0.2, 0.2]) translate([d, 0, 0]) cylinder(d=sma_d, h=wall + 0.2); }   // vertical oval: 0.4 mm taller than wide (local x = height after the rotation), no flats
    }
}

module lid() {
    difference() {
        union() {
            rrect(ox, oy, 2.4);
            // inner lip for alignment
            translate([wall + 0.3, wall + 0.3, 2.4]) difference() { rrect(ix - 0.6, iy - 0.6, 2.2, 1.5); translate([1.6, 1.6, -0.1]) rrect(ix - 3.8, iy - 3.8, 2.6, 1);
            }
            for (p=screws) translate([p[0], p[1], 0]) cylinder(d=9, h=2.4);   // tabs outside the walls
        }
        for (p=screws) translate([p[0], p[1], -0.1]) { cylinder(d=3.4, h=3); cylinder(d1=6.4, d2=3.4, h=2); }
        // vent slots over the Pi processor area
        for (k=[0:5]) translate([ox/2 - 20 + k*8, oy/2 - 16, -0.1]) rrect(3, 32, 3, 1.5);
    }
}

if (part == "base") base();
else if (part == "lid") lid();
else { base(); translate([0, 0, stand + inner_h + 8]) lid(); }
