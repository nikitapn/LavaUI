// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "ExtensionFixtures",
    dependencies: [.package(path: "../guest-sdk")],
    targets: [
        .executableTarget(name: "Demo", dependencies: [.product(name: "ExtensionGuest", package: "guest-sdk")]),
    ]
)
