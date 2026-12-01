// swift-tools-version: 6.4
import PackageDescription

// A paired WASM extension (ADR 004):
// - `SwiftTestProtocol`: shared BinaryCoding wire messages (stdlib-only)
// - `SwiftTestModel` (`model.wasm`): runs `swift test list` / `swift test` in
//   `ModelHost.workspaceRoot` — locally in LavaEditor OR remotely on LavaEditorHost
// - The same `model.wasm` also serves the "Swift Tests" gutter lens
//   (`documentActions`): a ▶ and a Run hint on every test in a Swift file,
//   found by `SwiftTestDiscovery`.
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
        // Finds the tests in one file for the gutter: a scanner, stdlib only
        // (`./check-discovery.sh` checks it natively).
        .target(name: "SwiftTestDiscovery"),
        .executableTarget(
            name: "SwiftTestModel",
            dependencies: [
                "SwiftTestProtocol",
                "SwiftTestDiscovery",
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
