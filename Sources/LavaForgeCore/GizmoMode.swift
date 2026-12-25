/// Which transform operation the 3D viewport gizmo performs.
public enum GizmoMode: UInt8, Equatable, Sendable, CaseIterable {
    case move = 0
    case rotate = 1
    case scale = 2
}
