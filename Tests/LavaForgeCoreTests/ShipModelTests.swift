import LavaForgeMath
import XCTest

@testable import LavaForgeCore

final class ShipModelTests: XCTestCase {
    func testItsMeshesFaceOutwards() {
        for (name, mesh) in [("paint", ShipModel.paint)] + [ShipModel.Piece.dark, .glass, .glow, .flame].map({ ("\($0)", ShipModel.mesh($0)) }) {
            XCTAssertFalse(mesh.indices.isEmpty, name)
            XCTAssertEqual(mesh.indices.count % 3, 0, name)
            var turned = 0
            for i in stride(from: 0, to: mesh.indices.count, by: 3) {
                let at = (0..<3).map { Int(mesh.indices[i + $0]) }, v = at.map { mesh.positions[$0] }
                let n = (v[1] - v[0]).cross(v[2] - v[0])
                if n.length > 1e-7, n.dot(mesh.normals[at[0]]) < 0 { turned += 1 }
            }
            XCTAssertEqual(turned, 0, name)
        }
    }

    /// Whoever stands at the helm, and the way there from the ramp, is in no
    /// wall: some axis parts each point from each hull.
    func testThereIsRoomToWalkToTheHelm() {
        for z in stride(from: Float(-1.75), through: 2.8, by: 0.2) {
            for y in [ShipModel.floor + 0.1, ShipModel.floor + 1.8] {
                for x in [Float(-0.35), 0, 0.35] {
                    let p = Vec3(x, y, z)
                    for (i, hull) in ShipModel.hulls.enumerated() {
                        let apart = (0..<400).contains { k in
                            let a = Float(k) * 2.39996, c = 1 - 2 * (Float(k) + 0.5) / 400, s = (1 - c * c).squareRoot()
                            let axis: Float = k < 3 ? 1 : -1
                            // The axes themselves, and a ball of others.
                            let d = k < 6 ? Vec3(k % 3 == 0 ? axis : 0, k % 3 == 1 ? axis : 0, k % 3 == 2 ? axis : 0)
                                : Vec3(s * cosf(a), c, s * sinf(a))
                            return hull.allSatisfy { $0.dot(d) < p.dot(d) }
                        }
                        XCTAssertTrue(apart, "hull \(i) at \(p)")
                    }
                }
            }
        }
    }
}
