#include <stdint.h>

// What a LavaUI guest asks of the editor that hosts it: fonts. A guest lays
// out text and records glyphs, but the faces, their shaping and their
// metrics are the editor's — the same FreeType and HarfBuzz the editor draws
// with, so a guest's measurements are the ones the replay will draw
// (docs/adr-002-wasm-view-layout.md).

#define LAVA_UI_IMPORT(name) __attribute__((import_module("lava_ui_v1"), import_name(name)))

/// A face of `path` at `size26_6`; a handle, or -1.
LAVA_UI_IMPORT("font_load")
int32_t lava_font_load(const void *_Nullable path, uint32_t length, uint32_t size26_6, uint32_t face_index,
                       uint32_t raster);
LAVA_UI_IMPORT("font_set_features")
int32_t lava_font_set_features(int32_t font, const void *_Nullable features, uint32_t length);
LAVA_UI_IMPORT("font_set_tracking")
void lava_font_set_tracking(int32_t font, float tracking);
/// Writes width, height, ascent, descent. `mode` is Yoga's measure mode;
/// `avail_width` is ignored when it is undefined (0).
LAVA_UI_IMPORT("font_measure")
void lava_font_measure(int32_t font, const void *_Nullable text, uint32_t length, float avail_width, int32_t mode,
                       float *_Nonnull out);
/// The face's identity: SHA-256 of its file's bytes, in hex — the digest the
/// editor's renderer keys faces by. Writes it when it fits in `capacity` and
/// returns its length; -1 for no such face.
LAVA_UI_IMPORT("font_digest")
int32_t lava_font_digest(int32_t font, void *_Nullable out, uint32_t capacity);
/// Shapes `text`, writing up to `capacity` glyphs of five 32-bit words each
/// (glyph id, cluster, x, y, advance). Returns how many there are, which
/// may be more than were written.
LAVA_UI_IMPORT("font_shape")
int32_t lava_font_shape(int32_t font, const void *_Nullable text, uint32_t length, void *_Nullable out,
                        int32_t capacity);
/// Wraps `text` at `avail_width`, writing the lines, each ended by a NUL,
/// when they fit in `capacity` bytes. Returns the bytes they take, which
/// may be more than `capacity`. Lines are text, not offsets: the editor's
/// wrapping collapses a run of spaces at a break into one.
LAVA_UI_IMPORT("font_wrap")
int32_t lava_font_wrap(int32_t font, const void *_Nullable text, uint32_t length, float avail_width,
                       void *_Nullable lines, uint32_t capacity);

/// The face the editor draws the guest's slot 0 with — the view's own text
/// face, which the guest must lay out with too. Writes its path when it fits
/// in `capacity` and `size26_6`, face index and raster flags to `params`;
/// returns the path's length, or -1 when there is none a guest can name.
LAVA_UI_IMPORT("font_viewport")
int32_t lava_font_viewport(void *_Nullable path, uint32_t capacity, uint32_t *_Nonnull params);

/// The faces, in order, the editor falls back to for characters a face
/// lacks, as paths a guest can load: each ended by a NUL, written when they
/// fit in `capacity` bytes. Returns the bytes they take. A guest attaches
/// them with `UIFont.useFallbacks`, as an app does natively.
LAVA_UI_IMPORT("font_fallbacks")
int32_t lava_font_fallbacks(void *_Nullable paths, uint32_t capacity);

// Resources: what a guest's `UIFont` and `UIImage` stamp into its draw
// commands. The ids are the host's, and the host maps them to the renderer's
// when it replays the frame.

/// A font's id for `GlyphInstance.fontId`; 0 if the face will not load.
LAVA_UI_IMPORT("resource_register_font")
uint32_t lava_resource_register_font(const void *_Nullable path, uint32_t length, uint32_t size26_6,
                                     uint32_t face_index, uint32_t raster);
/// An image's id for `Image` commands, its decoded size written to `size`
/// (width, height); 0 if it will not load.
LAVA_UI_IMPORT("resource_register_image")
uint32_t lava_resource_register_image(const void *_Nullable path, uint32_t length, uint32_t max_pixel_size,
                                      uint32_t turn, float *_Nonnull size);
/// Uploads raw pixels rasterized by the guest as a new texture; returns its
/// id for `Image` commands, or 0 if rejected/over budget.
LAVA_UI_IMPORT("resource_upload_pixels")
uint32_t lava_resource_upload_pixels(const void *_Nullable pixels, uint32_t length, uint32_t width, uint32_t height,
                                     uint32_t stride, uint32_t format);
LAVA_UI_IMPORT("resource_release_image")
void lava_resource_release_image(const void *_Nullable key, uint32_t length);

// The editor's look.

/// Which theme is current: a number that changes when the editor's theme
/// does. Cheap; a guest asks before each frame.
LAVA_UI_IMPORT("theme_generation")
uint32_t lava_theme_generation(void);
/// The editor's theme in `ThemeWire`'s bytes, written when they fit in
/// `capacity`. Returns their length.
LAVA_UI_IMPORT("theme_get")
int32_t lava_theme_get(void *_Nullable out, uint32_t capacity);

// The document the view is about: the tab it previews.

/// Which text is current: a number that changes when the document does.
/// Cheap; a guest asks before each frame.
LAVA_UI_IMPORT("document_generation")
uint32_t lava_document_generation(void);
/// The document's text, UTF-8, written when it fits in `capacity`. Returns
/// its length. At most 8 MiB: the editor previews nothing larger.
LAVA_UI_IMPORT("document_get")
int32_t lava_document_get(void *_Nullable out, uint32_t capacity);
/// The document's path as the editor knows it, written when it fits in
/// `capacity`; empty for a document never saved. A name to show, not a file
/// the guest can open. Returns its length.
LAVA_UI_IMPORT("document_path")
int32_t lava_document_path(void *_Nullable out, uint32_t capacity);

// Frames.

/// One finished frame: the commands and the side buffers they index into,
/// laid out as the engine's structs (draw_command.hpp). The host copies them
/// before returning.
LAVA_UI_IMPORT("frame_submit")
void lava_frame_submit(const void *_Nullable commands, uint32_t command_count,
                       const void *_Nullable glyphs, uint32_t glyph_count,
                       const void *_Nullable mesh_vertices, uint32_t mesh_vertex_count,
                       const void *_Nullable spatial_vertices, uint32_t spatial_vertex_count,
                       const void *_Nullable gradients, uint32_t gradient_count);

// View<->Model channel (ADR 004).

/// Sends one whole message from the view to its paired model. Non-blocking:
/// returns 0 if accepted, 1 if the outbound queue is full, -1 if no model
/// channel is attached.
LAVA_UI_IMPORT("channel_send")
int32_t lava_channel_send(const void *_Nullable bytes, uint32_t length);

/// Polls the next queued event from the paired model.
/// Sets `*kind`: 0 = empty, 1 = message (written to `out` and consumed when
/// it fits in `capacity`; returns required byte length), 2 = reset (consumed,
/// returns 0).
LAVA_UI_IMPORT("channel_poll")
int32_t lava_channel_poll(uint32_t *_Nonnull kind, void *_Nullable out, uint32_t capacity);
