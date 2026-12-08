// swift-tools-version: 6.0
import PackageDescription

// A LavaForge project's scripts: one shared library, `Scripts`, which the
// engine loads while it runs and loads again after each build. LavaForge
// builds it itself when a source file here changes.
let package = Package(
    name: "Scripts",
    products: [
        .library(name: "Scripts", type: .dynamic, targets: ["Scripts"]),
    ],
    dependencies: [
        .package(path: "../../../ForgeSDK"),
    ],
    targets: [
        .target(name: "Scripts", dependencies: [.product(name: "LavaForgeScript", package: "ForgeSDK")]),
    ]
)
