// swift-tools-version: 6.0
import PackageDescription

// WasmKit built once, in release, as one static library, which the main
// package links in place of WasmKit's sources when it is there — in debug
// builds too. A WebAssembly interpreter compiled at -Onone runs guests about
// fifty times slower; SwiftPM cannot build one dependency optimised inside a
// debug build (an `-O` unsafe flag halves it at best: the rest needs
// whole-module optimisation, which a debug build's per-file layout refuses).
//
// Built by `scripts/prebuild-wasmkit.sh`. Keep the version in step with the
// main package's `wasmKitVersion`: one that differs is ignored there.
let package = Package(
    name: "WasmKitPrebuilt",
    products: [.library(name: "WasmKitPrebuilt", type: .static, targets: ["WasmKitPrebuilt"])],
    dependencies: [.package(url: "https://github.com/swiftwasm/WasmKit.git", exact: "0.5.0")],
    targets: [
        .target(name: "WasmKitPrebuilt", dependencies: [
            .product(name: "WasmKit", package: "WasmKit"),
            .product(name: "WasmKitWASI", package: "WasmKit"),
            .product(name: "WAT", package: "WasmKit"),
        ]),
    ]
)
