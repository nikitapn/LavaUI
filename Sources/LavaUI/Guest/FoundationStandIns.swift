#if os(WASI)
// The few Foundation types LavaUI's public API names, for a guest that links
// no Foundation. Only what LavaUI itself uses; a guest's own code reads them
// the same way it would read Foundation's.

public typealias CGFloat = Double

public struct CGPoint: Equatable, Hashable, Sendable {
    public var x: CGFloat
    public var y: CGFloat
    public static let zero = CGPoint(x: 0, y: 0)
    public init(x: CGFloat, y: CGFloat) { self.x = x; self.y = y }
}

public struct CGSize: Equatable, Hashable, Sendable {
    public var width: CGFloat
    public var height: CGFloat
    public static let zero = CGSize(width: 0, height: 0)
    public init(width: CGFloat, height: CGFloat) { self.width = width; self.height = height }
}

public struct CGRect: Equatable, Hashable, Sendable {
    public var origin: CGPoint
    public var size: CGSize
    public static let zero = CGRect(origin: .zero, size: .zero)

    public init(origin: CGPoint, size: CGSize) { self.origin = origin; self.size = size }
    public init(x: CGFloat, y: CGFloat, width: CGFloat, height: CGFloat) {
        self.init(origin: CGPoint(x: x, y: y), size: CGSize(width: width, height: height))
    }

    public var minX: CGFloat { min(origin.x, origin.x + size.width) }
    public var maxX: CGFloat { max(origin.x, origin.x + size.width) }
    public var minY: CGFloat { min(origin.y, origin.y + size.height) }
    public var maxY: CGFloat { max(origin.y, origin.y + size.height) }
    public var midX: CGFloat { (minX + maxX) / 2 }
    public var midY: CGFloat { (minY + maxY) / 2 }
    public var width: CGFloat { abs(size.width) }
    public var height: CGFloat { abs(size.height) }
    public var isEmpty: Bool { size.width == 0 || size.height == 0 }

    /// Half-open, as Core Graphics': the far edges are outside.
    public func contains(_ point: CGPoint) -> Bool {
        point.x >= minX && point.x < maxX && point.y >= minY && point.y < maxY
    }

    public func offsetBy(dx: CGFloat, dy: CGFloat) -> CGRect {
        CGRect(x: origin.x + dx, y: origin.y + dy, width: size.width, height: size.height)
    }

    public func insetBy(dx: CGFloat, dy: CGFloat) -> CGRect {
        CGRect(x: minX + dx, y: minY + dy, width: width - 2 * dx, height: height - 2 * dy)
    }

    public func intersects(_ other: CGRect) -> Bool {
        minX < other.maxX && other.minX < maxX && minY < other.maxY && other.minY < maxY
    }
}

/// A dropped file, which is all a guest's `URL` ever is.
public struct URL: Equatable, Hashable, Sendable {
    public let path: String
    public init(fileURLWithPath path: String) { self.path = path }
    public var lastPathComponent: String { FilePath.lastComponent(path) }
}

#endif
