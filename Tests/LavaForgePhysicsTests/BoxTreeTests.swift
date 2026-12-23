import CLavaForgePhysics
import XCTest

/// The tree finds what trying every box finds.
final class BoxTreeTests: XCTestCase {
    private typealias V = SIMD3<Float>
    private struct Rng: RandomNumberGenerator {
        var state: UInt64 = 0x9e37_79b9_7f4a_7c15
        mutating func next() -> UInt64 {
            state ^= state << 13; state ^= state >> 7; state ^= state << 17
            return state
        }
    }

    func testFindsWhatIsThere() {
        var rng = Rng()
        func v(_ r: ClosedRange<Float>) -> V { V(.random(in: r, using: &rng), .random(in: r, using: &rng), .random(in: r, using: &rng)) }
        func a(_ v: V) -> [Float] { [v.x, v.y, v.z] }
        let tree = lf_box_tree_create()!
        defer { lf_box_tree_destroy(tree) }
        var boxes: [UInt64: (id: Int32, lo: V, hi: V)] = [:]
        for tag in 0..<3000 as Range<UInt64> {
            let lo = v(-40...40), hi = lo + v(0.1...3)
            boxes[tag] = (lf_box_tree_add(tree, a(lo), a(hi), tag), lo, hi)
        }
        for tag in stride(from: 0, to: 3000, by: 3) as StrideTo<UInt64> {
            lf_box_tree_remove(tree, boxes.removeValue(forKey: tag)!.id)
        }
        var tags = [UInt64](repeating: 0, count: 4000)
        func all(_ hit: (V, V) -> Bool) -> Set<UInt64> { Set(boxes.filter { hit($0.value.lo, $0.value.hi) }.keys) }
        var total = 0
        for _ in 0..<200 {
            let lo = v(-40...40), hi = lo + v(0...30)
            let n = Int(lf_box_tree_touching(tree, a(lo), a(hi), &tags, UInt32(tags.count)))
            XCTAssertEqual(Set(tags[..<n]), all { l, h in
                (0..<3).allSatisfy { l[$0] <= hi[$0] && h[$0] >= lo[$0] }
            })

            let from = v(-40...40), way = v(-80...80), r = Float.random(in: 0.01...4, using: &rng)
            let m = Int(lf_box_tree_along(tree, a(from), a(way), r, &tags, UInt32(tags.count)))
            let found = Set(tags[..<m])
            // The ray against the box grown by `r`: none of these may be missed.
            let expected = all { l, h in
                var t0: Float = 0, t1: Float = 1
                for i in 0..<3 {
                    let a = (l[i] - r - from[i]) / way[i], b = (h[i] + r - from[i]) / way[i]
                    t0 = max(t0, min(a, b)); t1 = min(t1, max(a, b))
                }
                return t0 <= t1 - 1e-4
            }
            XCTAssertTrue(found.isSuperset(of: expected))
            XCTAssertLessThan(found.count, expected.count * 2 + 20)
            total += expected.count
        }
        XCTAssertGreaterThan(total, 1000)
        // More than there is room for: it still says how many.
        XCTAssertEqual(lf_box_tree_touching(tree, [-200, -200, -200], [200, 200, 200], &tags, 5), 2000)
    }
}
