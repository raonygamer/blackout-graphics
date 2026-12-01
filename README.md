# Blackout Graphics

This optional module adds the Graphics page to Options. MSAA controls scene sample count, SMAA smooths edges in the finished frame, and texture filtering controls sampling on surfaces viewed at an angle. Draw distance and reload blur apply during gameplay. The baseline renderer runs independently of this package.

## Building the package

The maintained source for this optional module is in [Blackout Mods](https://github.com/raonygamer/blackout-mods/tree/main/packages/blackout-graphics).

From a configured [blackout-mods](https://github.com/raonygamer/blackout-mods) checkout, build just this module with `cmake --build out/build/linux-release --target blackout-graphics`. The build writes `blackout-graphics@<version>.bmod` in the build directory. Import the archive from **Options → Mods**.
