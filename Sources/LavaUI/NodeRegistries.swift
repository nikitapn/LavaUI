/// Every process-wide registry keyed by `NodeID`, in one place, so the paths
/// that drop nodes cannot drift apart on which ones they clear.
enum NodeRegistries {
    static func forget(_ ids: Set<NodeID>) {
        ScrollRouter.unregisterAll(ids: ids)
        DropRouter.unregisterAll(ids: ids)
        FileDragRouter.unregisterAll(ids: ids)
        DragGestureRouter.unregisterAll(ids: ids)
        PressObserverRouter.unregisterAll(ids: ids)
        FocusableRouter.unregisterAll(ids: ids)
        FocusTargets.unregisterAll(ids: ids)
        FocusBindings.unregisterAll(ids: ids)
        FocusLoss.unregisterAll(ids: ids)
        HoverState.unregisterAll(ids: ids)
        PointerCapture.discard(ids: ids)
    }
}
