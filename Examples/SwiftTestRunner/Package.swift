// swift-tools-version: 6.4
import PackageDescription

// A paired WASM extension (ADR 004):
// - `SwiftTestProtocol`: shared BinaryCoding wire messages (stdlib-only)
// - `SwiftTestModel` (`model.wasm`): runs `swift test list` / `swift test` in
//   `ModelHost.workspaceRoot` — locally in LavaEditor OR remotely on LavaEditorHost
// - `SwiftTestView` (`view.wasm`): interactive LavaUI runner tab running in
//   LavaEditor and exchanging typed snapshots over `GuestChannel`
let package = Package(
    name: "SwiftTestRunner",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .target(
            name: "SwiftTestProtocol",
            dependencies: [
                .product(name: "LavaBinaryCoding", package: "helloworld"),
            ]
        ),
        .executableTarget(
            name: "SwiftTestModel",
            dependencies: [
                "SwiftTestProtocol",
                .product(name: "LavaModelGuest", package: "helloworld"),
            ]
        ),
        .executableTarget(
            name: "SwiftTestView",
            dependencies: [
                "SwiftTestProtocol",
                .product(name: "LavaUIGuest", package: "helloworld"),
            ]
        ),
    ]
)
