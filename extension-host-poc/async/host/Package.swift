// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "AsyncExtensionHost",
    products: [.executable(name: "async-extension-host", targets: ["AsyncHost"])],
    dependencies: [
        .package(url: "https://github.com/swiftwasm/WasmKit.git", exact: "0.5.0"),
    ],
    targets: [
        .executableTarget(name: "AsyncHost", dependencies: [
            .product(name: "WasmKit", package: "WasmKit"),
            .product(name: "WasmKitWASI", package: "WasmKit"),
        ], swiftSettings: [.swiftLanguageMode(.v5)]),
    ]
)
