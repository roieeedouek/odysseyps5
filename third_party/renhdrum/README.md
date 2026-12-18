# RenHDrum 0.7.2

The Windows runtime uses the [RenHDrum recomp C bridge](https://github.com/trzz1214/RenHDrum/tree/v0.7.2/integrations/recomp-c)
under the MIT license. `renhdrum.h` is from the [v0.7.2 release](https://github.com/trzz1214/RenHDrum/releases/tag/v0.7.2).
The bridge loads the optional DLL beside the executable and checks its ABI.

Local bridge changes keep SDL event pumping on Odyssey's main thread and guard the Windows header macro against
redefinition.
