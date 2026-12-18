// Super Mario Odyssey 1.4.1 (main build b424be150a8e7d78): its main exports almost no symbols (44 of 1.0.0's 90,530),
// so the game functions the runtime looks up by name (loader_find_symbol) come from this table instead - found by
// tools/match141.py (vtables through RTTI, code shape, call graph, fuzzy candidates checked by hand: tools/port141.py,
// tools/dis141.py, tools/refs141.py). Absent here, by what was found:
//   - agl::utl::DynamicTextureAllocator::calc: never called by the game, dropped from 1.4.1's build (no function sets
//     its 0x4000 flag); odyssey_120.c needs another way for its extra draws
//   - sead::system::HaltWithDetail / PrintStringImpl: no candidate (probably dropped with the release build's asserts)
//   - the completed-save builder's and heap diagnostics' names: not ported yet
#pragma once
#include <stdint.h>

#include "rt.h"  // (MAIN_ADDR: the addresses below are offsets in main, at PC or PS5 bases)

typedef struct { const char *name; uint64_t addr; } OdysseyV141Sym;

static const OdysseyV141Sym ODYSSEY_V141_SYMS[] = {
    // 120 FPS (runtime/hle/odyssey_120.c)
    {"_ZN10GameSystem8movementEv", MAIN_ADDR(0x4e2730)},                                   // vtable GameSystem slot 4
    {"_ZN19PlayerActorHakoniwa8movementEv", MAIN_ADDR(0x3c06b0)},                          // vtable slot 7
    {"_ZN2al15GameFrameworkNx9procDraw_Ev", MAIN_ADDR(0x6254b0)},                          // vtable slot 30
    {"_ZNK10StageScene8drawMainEv", MAIN_ADDR(0x473270)},                                  // vtable slot 8
    {"_ZNK20DemoChangeWorldScene8drawMainEv", MAIN_ADDR(0x446d80)},                        // fuzzy 0.47, same size
    {"_ZNK9DemoScene8drawMainEv", MAIN_ADDR(0x448390)},                                   // vtable DemoScene slot 8
    {"_ZN2al13getProjectionEPKNS_10IUseCameraEi", MAIN_ADDR(0x5b3e10)},                    // code shape
    {"_ZNK4sead10Projection25getDeviceProjectionMatrixEv", MAIN_ADDR(0x967d30)},           // call graph
    {"_ZN4sead15GameFrameworkNx9procCalc_Ev", MAIN_ADDR(0x9421a0)},                        // vtable slot 31
    {"_ZN4sead13ControllerMgr4calcEv", MAIN_ADDR(0x964b10)},                               // vtable slot 22
    {"_ZN2al18updateGraphicsPrevEPNS_5SceneE", MAIN_ADDR(0x74e940)},                       // code shape
    {"_ZNK4sead12LookAtCamera14doUpdateMatrixEPNS_8Matrix34IfEE", MAIN_ADDR(0x9661a0)},    // vtable slot 4
    {"_ZN3agl3utl23DynamicTextureAllocator9sInstanceE", MAIN_ADDR(0x14af318)},              // 30 functions' GOT use agree
                                                                                       // (its GOT slot 0x7001366240)
    // skeletal poses at the half tick (runtime/hle/odyssey_pose.c)
    {"_ZN2al13AnimPlayerSkl11calcSklAnimEv", MAIN_ADDR(0x571770)},                         // call graph
    {"_ZN2nn3g3d11SkeletonObj17CalculateSkeletonEi", MAIN_ADDR(0x8f41ac)},                 // code shape
    // (not inlined after all: a 19-instruction dispatcher that sets the skeleton's flags and branches to the body for its
    // scale mode, so it has no code shape in common with 1.0.0's; ModelCtrl::calc, 0x70006ad920, calls it with the
    // skeleton and the scaled base matrix, as 1.0.0's does)
    {"_ZN2nn3g3d11SkeletonObj17CalculateWorldMtxERKNS_4util4neon22MatrixRowMajor4x3fTypeE", MAIN_ADDR(0x8f4160)},
    // sead
    {"_ZN4sead6system4HaltEv", MAIN_ADDR(0x97bfa0)},                                       // code shape
    // the stage (runtime/hle/odyssey_warp.c)
    {"_ZN10StageScene4initERKN2al13SceneInitInfoE", MAIN_ADDR(0x46e7a0)},                  // vtable slot 3
    {"_ZN10StageScene7controlEv", MAIN_ADDR(0x472af0)},                                    // vtable slot 7
    // Warp test tool: verified constructor fields/call sites and neighboring wrappers in both builds.
    {"_ZN15ChangeStageInfoC1EPK14GameDataHolderPKcS4_biNS_15SubScenarioTypeE", MAIN_ADDR(0x21c040)},
    {"_ZN16GameDataFunction18tryChangeNextStageE20GameDataHolderWriterPK15ChangeStageInfo", MAIN_ADDR(0x4d2c50)},
    {"_ZN16GameDataFunction35tryChangeNextStageWithDemoWorldWarpE20GameDataHolderWriterPKc", MAIN_ADDR(0x4d2d30)},
    // (the painting warp, for the warp tests: 0x20 after the one above as in 1.0.0, a branch to GameDataHolder's at
    // 0x70004db0f0 - the same code: the +0x49 flag, GameDataFile at +0x20, changeNextStageWithWorldWarpHole, reset)
    {"_ZN16GameDataFunction35tryChangeNextStageWithWorldWarpHoleE20GameDataHolderWriterPKc", MAIN_ADDR(0x4d2d50)},
    {"_ZN16GameDataFunction19getCurrentStageNameE22GameDataHolderAccessor", MAIN_ADDR(0x4d2df0)},
    // The menu's Language over the save's (runtime/hle/odyssey_language.c): matched by code shape (tools/match141.py
    // and the disassembly: the 0x38-byte RamReadStream read, then format "%s" into +0x50)
    {"_ZN14GameDataHolder44readFromSaveDataBufferCommonFileOnlyLanguageEv", MAIN_ADDR(0x4dba00)},
    {"_ZN14GameDataHolder11setLanguageEPKc", MAIN_ADDR(0x4db010)},
    {"_ZN2al21getSaveDataWorkBufferEv", MAIN_ADDR(0x74b1d0)},  // (the reader's first call)
    // The mouse camera (runtime/hle/input.c): what ProjectCameraInput::calcInputStick (0x70000c1310) branches to
    {"_ZN20PlayerCameraFunction19calcCameraMoveInputEPN4sead7Vector2IfEEPKN2al9LiveActorE", MAIN_ADDR(0x5172b0)},
};

// Addresses the runtime uses directly for 1.0.0, and their 1.4.1 counterparts
#define ODYSSEY_V141_ANIMPLAYERSKL_VTABLE MAIN_ADDR(0x12dbc28)   // al::AnimPlayerSkl's vtable + 0x10 (1.0.0: 0x7001dd63f8)
#define ODYSSEY_V141_BUFFER_MAP MAIN_ADDR(0x8fe8b4)             // nn::gfx::detail::BufferImpl::Map (1.0.0: 0x7000ae6e40)
#define ODYSSEY_V141_MODELKEEPER_CALC MAIN_ADDR(0x6b9ec0)       // al::ModelKeeper::calc (1.0.0: 0x700094c428)
#define ODYSSEY_V141_DRAWMAIN_CAMERA MAIN_ADDR(0x473354)        // in StageScene::drawMain (1.0.0: 0x70004ccbc8)
#define ODYSSEY_V141_UPDATE_VIEW_GPU MAIN_ADDR(0x5e77f0)        // al::GraphicsSystemInfo::updateViewGpu (1.0.0: 0x7000879c98)
