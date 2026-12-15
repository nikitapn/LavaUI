// swift-tools-version: 6.0
import PackageDescription

// What a LavaForge project's scripts are written against.
//
// A package of its own, not a product of the repository's: a project's
// scripts are rebuilt on every save while the engine runs, and depending on
// the root package would resolve and plan its whole graph (WasmKit,
// tree-sitter, nprpc) for a library of a few hundred lines. Nothing here
// depends on anything.
//
// `CLavaForgeScriptABI` is the boundary itself, and the engine includes the
// same header through this package.
let package = Package(
    name: "ForgeSDK",
    products: [
        .library(name: "LavaForgeMath", targets: ["LavaForgeMath"]),
        .library(name: "LavaForgeScript", targets: ["LavaForgeScript"]),
        .library(name: "CLavaForgeScriptABI", targets: ["CLavaForgeScriptABI"]),
    ],
    targets: [
        .target(name: "CLavaForgeScriptABI"),
        .target(name: "LavaForgeMath"),
        .target(name: "LavaForgeScript", dependencies: ["CLavaForgeScriptABI", "LavaForgeMath"]),
        .testTarget(name: "LavaForgeScriptTests", dependencies: ["LavaForgeScript", "LavaForgeMath", "CLavaForgeScriptABI"]),
    ]
)
