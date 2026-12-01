// swift-tools-version: 6.4
import PackageDescription

// A WASM extension with only a model (ADR 004, "Commands on a model"): menu
// commands, selection edits and line actions answered by `model.wasm`, with
// no view and no native library. Runs locally in LavaEditor, or on
// LavaEditorHost beside a remote folder.
let package = Package(
    name: "TextCommands",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .executableTarget(
            name: "TextCommandsModel",
            dependencies: [
                .product(name: "LavaModelGuest", package: "helloworld"),
            ]
        ),
    ]
)
