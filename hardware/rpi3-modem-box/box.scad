// RoboOS wall box: Raspberry Pi 3B/3B+ + 40-pin modem HAT (A7670E) + 2 x SMA panel connectors (GPS, LTE)
// Print: base (part="base") and lid (part="lid") separately, PETG or ASA, 0.2 mm layer, no supports.
// Open in OpenSCAD, set part below, F6, export STL.  Everything in mm.  Check the values marked CHECK on your parts.
part = "both";            // "base" | "lid" | "both" (preview)

wall   = 2.4;
gap    = 1.5;             // clearance around the Pi board
pi_w   = 85;  pi_d = 56;  // Pi 3B board
hole_x = 58;  hole_y = 49; // mounting holes (from the SD end / the bottom edge, 3.5 mm in)
stand  = 5;               // standoff height under the Pi PCB
inner_h = 40;             // free height above the floor (Pi 1.4 + header 8.5 + HAT + antenna cable room)  CHECK
ix = pi_w + 2*gap;  iy = pi_d + 2*gap;
ox = ix + 2*wall;   oy = iy + 2*wall;
pcb_top = stand + 1.4;    // z of the Pi PCB top
sma_d  = 6.5;             // SMA panel connector thread hole (typical 6.2-6.4 + flat)  CHECK
sma_y  = [34, 49];        // SMA holes in the SD-end wall (GPS, LTE) - the u.FL connectors of the HAT are at that end (photo)
sma_z  = 26;
ear_hole = 4.5;
usbc_y = 40;              // modem USB-C: position along the USB/Ethernet end wall from the micro-USB side (photo: next to the HAT audio jack)  CHECK
usbc_z = 19;              // centre height above the floor (HAT PCB top ~16.5 + half the connector)  CHECK
usbc_w = 20;  usbc_h = 11;   // opening for the plug body with its strain relief (overmold ~17 x 9), not just the port
usbc_wall = "end";       // "end" = USB/Ethernet end wall (usbc_y), "back" = the long wall away from the micro-USB side (usbc_x)
usbc_x = 62;              // used with usbc_wall = "back": position from the SD end
$fn = 40;

module rrect(x, y, h, r=3) { hull() for (i=[r, x-r], j=[r, y-r]) translate([i, j, 0]) cylinder(r=r, h=h); }

// position of the Pi board origin (SD end = x 0, micro-USB side = y 0) inside the box
module at_pi() translate([wall + gap, wall + gap, 0]) children();

module cut_x(y0, w, z0, h, side)   // window through the left (side=0) or right (side=1) wall
{ translate([side ? ox - wall - 0.1 : -0.1, y0 - w/2, z0]) cube([wall + 0.2 + (side ? 0 : 0), w, h]); }

module base() {
    difference() {
        union() {
            rrect(ox, oy, inner_h*0 + stand);                 // floor
            difference() { rrect(ox, oy, stand + inner_h);    // walls
                translate([wall, wall, 1.6]) rrect(ix, iy, stand + inner_h, 1.5); }
            // standoffs
            at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, 0]) cylinder(d=6, h=stand);
            // lid screw posts in the corners (M3)
            for (i=[wall+3.2, ox-wall-3.2], j=[wall+3.2, oy-wall-3.2]) translate([i, j, 0]) cylinder(d=7, h=stand+inner_h-3);
            // wall ears (screw holes)
            for (s=[-1, 1]) translate([ox/2 + s*(ox/2 + 8), oy/2, 0]) hull() { cylinder(d=14, h=3); translate([-s*8, 0, 0]) cylinder(d=14, h=3); }
        }
        // Pi standoff screw pilot holes (M2.5 self tapping)
        at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, 1.6]) cylinder(d=2.1, h=stand+1);
        // lid screw pilot holes (M3)
        for (i=[wall+3.2, ox-wall-3.2], j=[wall+3.2, oy-wall-3.2]) translate([i, j, 4]) cylinder(d=2.6, h=stand+inner_h);
        // ear holes (screw head 8 mm countersunk)
        for (s=[-1, 1]) translate([ox/2 + s*(ox/2 + 8 + 4), oy/2, -0.1]) { cylinder(d=ear_hole, h=4); translate([0,0,1.2]) cylinder(d1=ear_hole, d2=9, h=1.9); }
        // keyhole slots in the floor for two screws (hang on the wall first)
        for (j=[oy*0.28, oy*0.72]) translate([ox/2, j, -0.1]) hull() { cylinder(d=4.5, h=4); translate([0, 0, 0]) cylinder(d=4.5, h=4); }
        // ---- port windows (Pi 3B layout) ----
        at_pi() {
            // USB x2 + Ethernet on the right short wall (x = 85)
            for (y=[29, 47]) translate([pi_w - 1, y - 7.2, pcb_top - 0.5]) cube([wall + gap + 2, 14.4, 16.5]);
            translate([pi_w - 1, 10.25 - 8.2, pcb_top - 0.5]) cube([wall + gap + 2, 16.4, 14]);
            // SD card on the left short wall
            translate([-wall - gap - 1, 28 - 7, stand - 1]) cube([wall + gap + 2, 14, 4.5]);
            // micro-USB power, HDMI, audio on the bottom long wall (y = 0)
            translate([10.6 - 7, -wall - gap - 1, pcb_top - 1]) cube([14, wall + gap + 2, 8]); // micro-USB port
            translate([32 - 11, -wall - gap - 1, pcb_top - 1]) cube([22, wall + gap + 2, 12]);   // HDMI plug body
            translate([53.5, -wall - gap - 1, pcb_top + 3]) rotate([-90, 0, 0]) cylinder(d=8, h=wall + gap + 2);
        }
        // USB-C cable opening for the modem HAT (plug body + strain relief must pass)
        if (usbc_wall == "end")
            at_pi() translate([pi_w - 1, usbc_y, usbc_z]) rotate([0, 90, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([0, d, 0]) cylinder(d=usbc_h, h=wall + gap + 2);
        else
            at_pi() translate([usbc_x, pi_d + gap - 1, usbc_z]) rotate([-90, 0, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([d, 0, 0]) cylinder(d=usbc_h, h=wall + gap + 2);
        // SMA holes in the SD-end wall (GPS, LTE) - the u.FL connectors of the HAT are at that end (photo)
sma_z  = 26;
ear_hole = 4.5;
usbc_y = 40;              // modem USB-C: position along the USB/Ethernet end wall from the micro-USB side (photo: next to the HAT audio jack)  CHECK
usbc_z = 19;              // centre height above the floor (HAT PCB top ~16.5 + half the connector)  CHECK
usbc_w = 20;  usbc_h = 11;   // opening for the plug body with its strain relief (overmold ~17 x 9), not just the port
usbc_wall = "end";       // "end" = USB/Ethernet end wall (usbc_y), "back" = the long wall away from the micro-USB side (usbc_x)
usbc_x = 62;              // used with usbc_wall = "back": position from the SD end
$fn = 40;

module rrect(x, y, h, r=3) { hull() for (i=[r, x-r], j=[r, y-r]) translate([i, j, 0]) cylinder(r=r, h=h); }

// position of the Pi board origin (SD end = x 0, micro-USB side = y 0) inside the box
module at_pi() translate([wall + gap, wall + gap, 0]) children();

module cut_x(y0, w, z0, h, side)   // window through the left (side=0) or right (side=1) wall
{ translate([side ? ox - wall - 0.1 : -0.1, y0 - w/2, z0]) cube([wall + 0.2 + (side ? 0 : 0), w, h]); }

module base() {
    difference() {
        union() {
            rrect(ox, oy, inner_h*0 + stand);                 // floor
            difference() { rrect(ox, oy, stand + inner_h);    // walls
                translate([wall, wall, 1.6]) rrect(ix, iy, stand + inner_h, 1.5); }
            // standoffs
            at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, 0]) cylinder(d=6, h=stand);
            // lid screw posts in the corners (M3)
            for (i=[wall+3.2, ox-wall-3.2], j=[wall+3.2, oy-wall-3.2]) translate([i, j, 0]) cylinder(d=7, h=stand+inner_h-3);
            // wall ears (screw holes)
            for (s=[-1, 1]) translate([ox/2 + s*(ox/2 + 8), oy/2, 0]) hull() { cylinder(d=14, h=3); translate([-s*8, 0, 0]) cylinder(d=14, h=3); }
        }
        // Pi standoff screw pilot holes (M2.5 self tapping)
        at_pi() for (i=[3.5, 3.5+hole_x], j=[3.5, 3.5+hole_y]) translate([i, j, 1.6]) cylinder(d=2.1, h=stand+1);
        // lid screw pilot holes (M3)
        for (i=[wall+3.2, ox-wall-3.2], j=[wall+3.2, oy-wall-3.2]) translate([i, j, 4]) cylinder(d=2.6, h=stand+inner_h);
        // ear holes (screw head 8 mm countersunk)
        for (s=[-1, 1]) translate([ox/2 + s*(ox/2 + 8 + 4), oy/2, -0.1]) { cylinder(d=ear_hole, h=4); translate([0,0,1.2]) cylinder(d1=ear_hole, d2=9, h=1.9); }
        // keyhole slots in the floor for two screws (hang on the wall first)
        for (j=[oy*0.28, oy*0.72]) translate([ox/2, j, -0.1]) hull() { cylinder(d=4.5, h=4); translate([0, 0, 0]) cylinder(d=4.5, h=4); }
        // ---- port windows (Pi 3B layout) ----
        at_pi() {
            // USB x2 + Ethernet on the right short wall (x = 85)
            for (y=[29, 47]) translate([pi_w - 1, y - 7.2, pcb_top - 0.5]) cube([wall + gap + 2, 14.4, 16.5]);
            translate([pi_w - 1, 10.25 - 8.2, pcb_top - 0.5]) cube([wall + gap + 2, 16.4, 14]);
            // SD card on the left short wall
            translate([-wall - gap - 1, 28 - 7, stand - 1]) cube([wall + gap + 2, 14, 4.5]);
            // micro-USB power, HDMI, audio on the bottom long wall (y = 0)
            translate([10.6 - 7, -wall - gap - 1, pcb_top - 1]) cube([14, wall + gap + 2, 8]); // micro-USB port
            translate([32 - 11, -wall - gap - 1, pcb_top - 1]) cube([22, wall + gap + 2, 12]);   // HDMI plug body
            translate([53.5, -wall - gap - 1, pcb_top + 3]) rotate([-90, 0, 0]) cylinder(d=8, h=wall + gap + 2);
        }
        // USB-C cable opening for the modem HAT: in the USB/Ethernet end wall, above the Pi ports (photo)
        at_pi() translate([pi_w - 1, usbc_y, usbc_z]) rotate([0, 90, 0]) hull() for (d=[-(usbc_w-usbc_h)/2, (usbc_w-usbc_h)/2]) translate([0, d, 0]) cylinder(d=usbc_h, h=wall + gap + 2);
        // SMA holes (GPS, LTE) in the SD-end wall, D-shaped flat
        for (y=sma_y) translate([-0.1, wall + gap + y, sma_z]) rotate([0, 90, 0]) intersection() {
            cylinder(d=sma_d, h=wall + 0.2); translate([-2.95, -sma_d/2, 0]) cube([5.9, sma_d, wall + 0.2]); }
    }
}

module lid() {
    difference() {
        union() {
            rrect(ox, oy, 2.4);
            // inner lip for alignment
            translate([wall + 0.3, wall + 0.3, 2.4]) difference() { rrect(ix - 0.6, iy - 0.6, 2.2, 1.5); translate([1.6, 1.6, -0.1]) rrect(ix - 3.8, iy - 3.8, 2.6, 1); }
        }
        for (i=[wall+3.2, ox-wall-3.2], j=[wall+3.2, oy-wall-3.2]) translate([i, j, -0.1]) { cylinder(d=3.4, h=3); cylinder(d1=6.4, d2=3.4, h=2); }
        // vent slots over the Pi processor area
        for (k=[0:5]) translate([ox/2 - 20 + k*8, oy/2 - 16, -0.1]) rrect(3, 32, 3, 1.5);
        // window for the modem LEDs / SIM tray (CHECK position against your HAT)
        translate([ox - 38, oy - 22, -0.1]) rrect(22, 9, 3, 1.5);
    }
}

if (part == "base") base();
else if (part == "lid") lid();
else { base(); translate([0, 0, stand + inner_h + 8]) lid(); }
