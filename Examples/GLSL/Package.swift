// swift-tools-version: 6.4
import PackageDescription

// A model-only WASM extension: glslangValidator on GLSL shaders, as problems
// in the document (`documentActions`, after typing pauses) and as marks on
// the Explorer's rows (`fileDecorations`). `GLSLCheck` is the part that
// knows shaders and the compiler's output, stdlib only (`./check.sh`
// checks it natively).
let package = Package(
    name: "GLSL",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .target(name: "GLSLCheck"),
        .executableTarget(
            name: "GLSLModel",
            dependencies: [
                "GLSLCheck",
                .product(name: "LavaModelGuest", package: "helloworld"),
                .product(name: "LavaLanguageServer", package: "helloworld"),
            ]
        ),
    ]
)
