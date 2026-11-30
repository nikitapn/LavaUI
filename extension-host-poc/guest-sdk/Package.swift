// swift-tools-version: 6.4
import PackageDescription

let package = Package(
    name: "ExtensionGuest",
    products: [.library(name: "ExtensionGuest", targets: ["ExtensionGuest"])],
    targets: [
        .target(name: "CExtensionABI"),
        .target(name: "ExtensionGuest", dependencies: ["CExtensionABI"]),
    ]
)
