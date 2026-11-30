// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "AsyncGuest",
    dependencies: [.package(path: "../coding")],
    targets: [
        .target(name: "CHostAsync"),
        // Swift 5 mode: the runtime's hooks are C globals, written once
        // before the first task exists, which Swift 6 has no way to say.
        .target(name: "HostAsync", dependencies: ["CHostAsync"], swiftSettings: [.swiftLanguageMode(.v5)]),
        .executableTarget(name: "Model", dependencies: [
            "HostAsync", .product(name: "BinaryCoding", package: "coding"),
        ]),
    ]
)
