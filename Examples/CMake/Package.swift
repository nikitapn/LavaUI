// swift-tools-version: 6.4
import PackageDescription

// A model-only WASM extension: a language server for CMake files.
// `CMakeCore` is the part that reads CMake, stdlib only (`./check.sh` checks it
// natively); `CMakeModel` serves it to the editor.
let package = Package(
    name: "CMake",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .target(name: "CMakeCore"),
        .executableTarget(
            name: "CMakeModel",
            dependencies: [
                "CMakeCore",
                .product(name: "LavaModelGuest", package: "helloworld"),
                .product(name: "LavaLanguageServer", package: "helloworld"),
            ]
        ),
    ]
)
