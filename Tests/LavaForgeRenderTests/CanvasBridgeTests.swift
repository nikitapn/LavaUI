import CLavaForgeRender
import Foundation
import Testing

/// Verifies that Canvas borrows LFRenderer's existing VkDevice + VmaAllocator,
/// creates a GPU-sampled offscreen surface bound into TextureStore, renders a
/// DrawList, resizes cleanly, and tears down without touching the host VkDevice.
@Suite("CLavaForgeRender Canvas Bridge")
struct CanvasBridgeTests {
    /// Matches `canvas::DrawCommand` (32-byte C ABI layout).
    private struct RawDrawCommand {
        var kind: UInt32
        var x: Float
        var y: Float
        var w: Float
        var h: Float
        var color: UInt32
        var param: UInt32
        var aux: Float
    }

    @Test("Borrows VkDevice, creates GPU-sampled Canvas surface, renders, resizes, and destroys cleanly")
    func borrowedDeviceLifecycle() {
        let candidates = ["/dev/dri/renderD128", "/dev/dri/renderD129"]
        guard let node = candidates.first(where: { FileManager.default.fileExists(atPath: $0) }) else {
            return
        }

        var err = [CChar](repeating: 0, count: 512)
        let modifiers: [UInt64] = [0] // DRM_FORMAT_MOD_LINEAR
        guard let renderer = lf_renderer_create_with_ray_tracing(
            node, modifiers, modifiers.count, 0, &err, err.count
        ) else {
            Issue.record("lf_renderer_create failed: \(String(cString: err))")
            return
        }
        defer { lf_renderer_destroy(renderer) }

        let initOk = lf_renderer_canvas_init(renderer, &err, err.count)
        #expect(initOk == 1, "lf_renderer_canvas_init failed: \(String(cString: err))")

        var texSlot: Int32 = -1
        let surfId = lf_renderer_canvas_create_surface(
            renderer, 256, 128, 0, &texSlot, &err, err.count
        )
        #expect(surfId > 0, "create_surface failed: \(String(cString: err))")
        #expect(texSlot >= 0, "expected valid bindless texture slot")

        // Submit a rounded-rect background + accent bar DrawList (kind 0 = rect, 1 = roundedRect).
        let cmds: [RawDrawCommand] = [
            RawDrawCommand(kind: 0, x: 0, y: 0, w: 256, h: 128, color: 0xFF1A1D24, param: 0, aux: 0),
            RawDrawCommand(kind: 1, x: 12, y: 12, w: 232, h: 36, color: 0xFF38C964, param: 0, aux: 6),
        ]
        let renderOk = cmds.withUnsafeBytes { raw in
            lf_renderer_canvas_render_drawlist(
                renderer, surfId, raw.baseAddress, UInt32(cmds.count),
                nil, 0, nil, 0, nil, 0
            )
        }
        #expect(renderOk == 1)

        // Resize the surface and render again (verifies external descriptor rebinding).
        let resizeOk = lf_renderer_canvas_resize_surface(renderer, surfId, 512, 256, 1.0)
        #expect(resizeOk == 1)

        let renderOk2 = cmds.withUnsafeBytes { raw in
            lf_renderer_canvas_render_drawlist(
                renderer, surfId, raw.baseAddress, UInt32(cmds.count),
                nil, 0, nil, 0, nil, 0
            )
        }
        #expect(renderOk2 == 1)

        // Render high-level HMI items (rounded rect + border + HarfBuzz/FreeType UTF-8 text).
        let label = strdup("PLANT CONTROL HMI: 12.4 kW")!
        defer { free(label) }
        let items: [LFCanvasItem] = [
            LFCanvasItem(kind: 0, x: 0, y: 0, w: 512, h: 256, color: 0xFF1A1612, aux: 0, param: 0, text: nil),
            LFCanvasItem(kind: 1, x: 16, y: 16, w: 480, h: 64, color: 0xFF28A85A, aux: 8, param: 0, text: nil),
            LFCanvasItem(kind: 2, x: 16, y: 16, w: 480, h: 64, color: 0xFFFFFFFF, aux: 0, param: 2, text: nil),
            LFCanvasItem(kind: 3, x: 16, y: 16, w: 480, h: 64, color: 0xFFFFFFFF, aux: 20, param: 1, text: label),
        ]
        let itemsOk = items.withUnsafeBufferPointer { buf in
            lf_renderer_canvas_draw_items(renderer, surfId, buf.baseAddress, UInt32(buf.count))
        }
        #expect(itemsOk == 1)

        lf_renderer_canvas_destroy_surface(renderer, surfId)
    }
}
