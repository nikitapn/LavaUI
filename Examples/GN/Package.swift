// swift-tools-version: 6.4
import PackageDescription

// A model-only WASM extension: a language server for GN build files.
// `GNCore` is the part that reads GN, stdlib only (`./check.sh` checks it
// natively); `GNModel` serves it to the editor.
let package = Package(
    name: "GN",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .target(name: "GNCore"),
        .executableTarget(
            name: "GNModel",
            dependencies: [
                "GNCore",
                .product(name: "LavaModelGuest", package: "helloworld"),
                .product(name: "LavaLanguageServer", package: "helloworld"),
            ]
        ),
    ]
)
