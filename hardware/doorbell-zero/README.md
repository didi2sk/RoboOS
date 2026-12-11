# Doorbell board for a Pi Zero 2 W - PARKED DRAFT (not finished)

Idea: a one-sided board (laser / CNC 3018 at home) the size of the Zero (65 x 30 mm): 2x20 socket on the back,
SMD 0805 resistors / LEDs on the copper side, solder pads for wires (INMP441 microphone, MAX98357A amplifier,
speaker, 2 doorbell buttons, LEDs, 5 V in). Only the needed holes are drilled, all 40 header pads are drawn.

Pins used (same as the RoboOS defaults): I2S BCLK GPIO18 (pin 12), LRCLK GPIO19 (35), mic data GPIO20 (38),
amplifier data GPIO21 (40), LEDs GPIO23 / GPIO24 (16 / 18), buttons GPIO6 / GPIO5 (31 / 29), radar GPIO26 (37).

State: `gen.py` (parts + placement, pcbnew API) and `grid_route.py` (own one-layer A* router) are a work in
progress - the first layout was too big (65 x 74), the 65 x 30 SMD version was not placed / routed yet.
The owner decided to use a universal (perfboard) board for now. Kept here in case it is needed later.
