/// What of a sky the editor sets.
public struct SkySettings: Equatable, Sendable {
    public var dayMinutes: Float
    public var tiltDegrees: Float
    public var speed: Float

    public init(dayMinutes: Float = 24, tiltDegrees: Float = 18, speed: Float = 1) {
        self.dayMinutes = dayMinutes
        self.tiltDegrees = tiltDegrees
        self.speed = speed
    }
}
