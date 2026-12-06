#!/usr/bin/env python3
"""Generate louver plates P15/P20 and the sensor spacer jig as STL.

Dimensions from design/optical-filter-design.md:
- pixel pitch 10.16mm, cell opening 8.8mm square, wall 1.36mm
- array outer 42.0 x 42.0mm, flange 54 x 46mm, flange thickness 2mm
- depth h is measured from the sensor chip plane; fabrication height H
  (board top to plate top) = h + 5.4mm for the 3mm spacer implementation
- locating pins phi3 at x=+/-24, y=0 (one round, one x-slot on board side)
"""
from build123d import *

PITCH = 10.16
OPENING = 8.8
WALL = PITCH - OPENING  # 1.36
ARRAY = 42.0
FLANGE_X, FLANGE_Y, FLANGE_T = 54.0, 46.0, 2.0
CENTERS = [-15.24, -5.08, 5.08, 15.24]


def make_plate(h: float) -> Part:
    total_h = h + 5.4  # fabrication height H
    wall_h = total_h  # walls run full height; flange frame wraps the base
    with BuildPart() as part:
        # flange frame (open over the array area so light reaches sensors)
        Box(FLANGE_X, FLANGE_Y, FLANGE_T, align=(Align.CENTER, Align.CENTER, Align.MIN))
        Box(ARRAY, ARRAY, FLANGE_T, align=(Align.CENTER, Align.CENTER, Align.MIN),
            mode=Mode.SUBTRACT)
        # grid walls: 5 strips each direction, centered on cell boundaries
        bounds = [-20.32, -10.16, 0.0, 10.16, 20.32]
        for b in bounds:
            with Locations(Location((b, 0, 0))):
                Box(WALL, ARRAY, wall_h, align=(Align.CENTER, Align.CENTER, Align.MIN))
            with Locations(Location((0, b, 0))):
                Box(ARRAY, WALL, wall_h, align=(Align.CENTER, Align.CENTER, Align.MIN))
        # locating pins below flange
        for x in (-24.0, 24.0):
            with Locations(Location((x, 0, -2.0))):
                Cylinder(radius=1.5, height=2.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
    return part.part


def make_spacer_jig() -> Part:
    """3mm spacer plate: sensors rest flange-down on the jig while soldering.

    Holes phi4.4 clear the 4.0mm sensor flange; leads pass through the
    board holes below. Hole centers match pixel centers.
    """
    with BuildPart() as part:
        Box(46.0, 46.0, 3.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
        for x in CENTERS:
            for y in CENTERS:
                with Locations(Location((x, y, 0))):
                    Cylinder(radius=2.2, height=3.0,
                             align=(Align.CENTER, Align.CENTER, Align.MIN),
                             mode=Mode.SUBTRACT)
    return part.part


if __name__ == "__main__":
    import pathlib
    out = pathlib.Path(__file__).parent
    for name, h in [("plate-P15", 15.0), ("plate-P20", 20.0)]:
        p = make_plate(h)
        export_stl(p, str(out / f"{name}.stl"))
        bb = p.bounding_box()
        print(name, "bbox", [round(v, 2) for v in (bb.max.X - bb.min.X,
              bb.max.Y - bb.min.Y, bb.max.Z - bb.min.Z)],
              "vol", round(p.volume, 1))
    jig = make_spacer_jig()
    export_stl(jig, str(out / "spacer-jig-3mm.stl"))
    bb = jig.bounding_box()
    print("spacer-jig-3mm", "bbox", [round(v, 2) for v in (bb.max.X - bb.min.X,
          bb.max.Y - bb.min.Y, bb.max.Z - bb.min.Z)], "vol", round(jig.volume, 1))
