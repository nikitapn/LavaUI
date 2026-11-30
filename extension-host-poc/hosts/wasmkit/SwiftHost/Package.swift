// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "WasmKitExtensionHost",
    products: [.executable(name: "wasmkit-extension-host", targets: ["Host"])],
    dependencies: [
        .package(url: "https://github.com/swiftwasm/WasmKit.git", exact: "0.5.0"),
    ],
    targets: [
        .executableTarget(name: "Host", dependencies: [
            .product(name: "WasmKit", package: "WasmKit"),
            .product(name: "WAT", package: "WasmKit"),
            .product(name: "WasmParser", package: "WasmKit"),
        ]),
    ]
)
