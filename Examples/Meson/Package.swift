// swift-tools-version: 6.4
import PackageDescription

// A model-only WASM extension: a language server for Meson build files.
// `MesonCore` is the part that reads Meson, stdlib only (`./check.sh` checks it
// natively); `MesonModel` serves it to the editor.
let package = Package(
    name: "Meson",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .target(name: "MesonCore"),
        .executableTarget(
            name: "MesonModel",
            dependencies: [
                "MesonCore",
                .product(name: "LavaModelGuest", package: "helloworld"),
                .product(name: "LavaLanguageServer", package: "helloworld"),
            ]
        ),
    ]
)
