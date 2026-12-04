// What the GLSL extension's hover says about built-ins: each function's
// signatures and what it does, the `gl_*` variables, and the types — from
// the GLSL 4.60 specification, in its notation: `genType` is float or any
// vecN, `genIType`/`genUType`/`genBType` the int, uint and bool versions,
// `genDType` the double ones, `mat` any matrix. Stdlib only.

/// What hover shows for a word.
public struct BuiltinDoc: Equatable, Sendable {
    /// One line each.
    public var signatures: [String]
    public var summary: String
}

/// The built-in at `word`, or nil for a word GLSL does not define.
public func builtinDoc(for word: String) -> BuiltinDoc? {
    if let (signatures, summary) = functionDocs[word] {
        return BuiltinDoc(signatures: signatures.split(separator: "\n").map(String.init), summary: summary)
    }
    if let (declaration, summary) = variableDocs[word] {
        return BuiltinDoc(signatures: [declaration], summary: summary)
    }
    return typeDoc(word)
}

/// The identifier around a UTF-8 byte offset — on it, or just after it —
/// with its byte range.
public func identifier(at offset: Int, in text: String) -> (word: String, start: Int, end: Int)? {
    let bytes = Array(text.utf8)
    func isWord(_ b: UInt8) -> Bool {
        (b >= 0x30 && b <= 0x39) || (b >= 0x41 && b <= 0x5A) || (b >= 0x61 && b <= 0x7A) || b == 0x5F
    }
    guard offset >= 0, offset <= bytes.count else { return nil }
    var start = offset
    if start == bytes.count || !isWord(bytes[start]) {
        guard start > 0, isWord(bytes[start - 1]) else { return nil }
        start -= 1
    }
    while start > 0, isWord(bytes[start - 1]) { start -= 1 }
    var end = start
    while end < bytes.count, isWord(bytes[end]) { end += 1 }
    // A number is not an identifier.
    guard end > start, !(bytes[start] >= 0x30 && bytes[start] <= 0x39) else { return nil }
    return (String(decoding: bytes[start..<end], as: UTF8.self), start, end)
}

// MARK: - Functions

private let functionDocs: [String: (String, String)] = [
    // Angle and trigonometry
    "radians": ("genType radians(genType degrees)", "Converts degrees to radians: π/180 · degrees."),
    "degrees": ("genType degrees(genType radians)", "Converts radians to degrees: 180/π · radians."),
    "sin": ("genType sin(genType angle)", "The sine of an angle in radians."),
    "cos": ("genType cos(genType angle)", "The cosine of an angle in radians."),
    "tan": ("genType tan(genType angle)", "The tangent of an angle in radians."),
    "asin": ("genType asin(genType x)", "The angle whose sine is x, in [−π/2, π/2]. Undefined for |x| > 1."),
    "acos": ("genType acos(genType x)", "The angle whose cosine is x, in [0, π]. Undefined for |x| > 1."),
    "atan": ("genType atan(genType y, genType x)\ngenType atan(genType y_over_x)",
             "The arc tangent. With two arguments, the signs of x and y pick the quadrant, giving [−π, π]; with one, the result is in [−π/2, π/2]."),
    "sinh": ("genType sinh(genType x)", "The hyperbolic sine: (eˣ − e⁻ˣ) / 2."),
    "cosh": ("genType cosh(genType x)", "The hyperbolic cosine: (eˣ + e⁻ˣ) / 2."),
    "tanh": ("genType tanh(genType x)", "The hyperbolic tangent: sinh(x) / cosh(x)."),
    "asinh": ("genType asinh(genType x)", "The inverse hyperbolic sine."),
    "acosh": ("genType acosh(genType x)", "The inverse hyperbolic cosine; undefined for x < 1."),
    "atanh": ("genType atanh(genType x)", "The inverse hyperbolic tangent; undefined for |x| ≥ 1."),
    // Exponential
    "pow": ("genType pow(genType x, genType y)", "x raised to the power y. Undefined for x < 0, or x = 0 with y ≤ 0."),
    "exp": ("genType exp(genType x)", "The natural exponentiation of x: eˣ."),
    "log": ("genType log(genType x)", "The natural logarithm of x. Undefined for x ≤ 0."),
    "exp2": ("genType exp2(genType x)", "2 raised to the power x."),
    "log2": ("genType log2(genType x)", "The base-2 logarithm of x. Undefined for x ≤ 0."),
    "sqrt": ("genType sqrt(genType x)\ngenDType sqrt(genDType x)", "The square root of x. Undefined for x < 0."),
    "inversesqrt": ("genType inversesqrt(genType x)\ngenDType inversesqrt(genDType x)", "1 / √x. Undefined for x ≤ 0."),
    // Common
    "abs": ("genType abs(genType x)\ngenIType abs(genIType x)", "x if x ≥ 0, otherwise −x."),
    "sign": ("genType sign(genType x)\ngenIType sign(genIType x)", "1.0 if x > 0, 0.0 if x = 0, −1.0 if x < 0."),
    "floor": ("genType floor(genType x)", "The nearest integer less than or equal to x."),
    "trunc": ("genType trunc(genType x)", "The nearest integer to x whose absolute value is not larger than x's."),
    "round": ("genType round(genType x)", "The nearest integer to x; which way 0.5 goes is up to the implementation."),
    "roundEven": ("genType roundEven(genType x)", "The nearest integer to x, with 0.5 going to the nearest even integer."),
    "ceil": ("genType ceil(genType x)", "The nearest integer greater than or equal to x."),
    "fract": ("genType fract(genType x)", "The fractional part: x − floor(x)."),
    "mod": ("genType mod(genType x, float y)\ngenType mod(genType x, genType y)",
            "x modulo y: x − y · floor(x / y). Takes the sign of y, unlike C's fmod."),
    "modf": ("genType modf(genType x, out genType i)", "Splits x into its integer part, written to i, and its fractional part, returned; both take x's sign."),
    "min": ("genType min(genType x, genType y)\ngenType min(genType x, float y)", "The smaller of x and y, per component."),
    "max": ("genType max(genType x, genType y)\ngenType max(genType x, float y)", "The larger of x and y, per component."),
    "clamp": ("genType clamp(genType x, genType minVal, genType maxVal)\ngenType clamp(genType x, float minVal, float maxVal)",
              "min(max(x, minVal), maxVal): x held to [minVal, maxVal]. Undefined if minVal > maxVal."),
    "mix": ("genType mix(genType x, genType y, genType a)\ngenType mix(genType x, genType y, float a)\ngenType mix(genType x, genType y, genBType a)",
            "Linear blend of x and y: x · (1 − a) + y · a. With a bool a, picks y where a is true and x where it is false."),
    "step": ("genType step(genType edge, genType x)\ngenType step(float edge, genType x)", "0.0 where x < edge, otherwise 1.0."),
    "smoothstep": ("genType smoothstep(genType edge0, genType edge1, genType x)\ngenType smoothstep(float edge0, float edge1, genType x)",
                   "0.0 if x ≤ edge0, 1.0 if x ≥ edge1, and a smooth Hermite curve between: t·t·(3 − 2t) with t = clamp((x − edge0) / (edge1 − edge0), 0, 1)."),
    "isnan": ("genBType isnan(genType x)", "True where x is a NaN. Implementations may never produce or detect NaNs."),
    "isinf": ("genBType isinf(genType x)", "True where x is positive or negative infinity."),
    "floatBitsToInt": ("genIType floatBitsToInt(highp genType value)", "The bits of a float as a signed integer."),
    "floatBitsToUint": ("genUType floatBitsToUint(highp genType value)", "The bits of a float as an unsigned integer."),
    "intBitsToFloat": ("genType intBitsToFloat(highp genIType value)", "A signed integer's bits read as a float."),
    "uintBitsToFloat": ("genType uintBitsToFloat(highp genUType value)", "An unsigned integer's bits read as a float."),
    "fma": ("genType fma(genType a, genType b, genType c)", "a · b + c, rounded once when the result is `precise`."),
    "frexp": ("genType frexp(highp genType x, out highp genIType exp)", "Splits x into a significand in [0.5, 1.0), returned, and a power of two, written to exp."),
    "ldexp": ("genType ldexp(highp genType x, highp genIType exp)", "x · 2^exp."),
    // Packing
    "packUnorm2x16": ("highp uint packUnorm2x16(vec2 v)", "Two floats in [0, 1] as 16-bit unsigned normalized integers in one uint."),
    "unpackUnorm2x16": ("vec2 unpackUnorm2x16(highp uint p)", "The reverse of packUnorm2x16."),
    "packSnorm2x16": ("highp uint packSnorm2x16(vec2 v)", "Two floats in [−1, 1] as 16-bit signed normalized integers in one uint."),
    "unpackSnorm2x16": ("vec2 unpackSnorm2x16(highp uint p)", "The reverse of packSnorm2x16."),
    "packUnorm4x8": ("uint packUnorm4x8(vec4 v)", "Four floats in [0, 1] as 8-bit unsigned normalized integers in one uint."),
    "unpackUnorm4x8": ("vec4 unpackUnorm4x8(highp uint p)", "The reverse of packUnorm4x8."),
    "packHalf2x16": ("uint packHalf2x16(vec2 v)", "Two floats as 16-bit half floats in one uint, the first in the low bits."),
    "unpackHalf2x16": ("vec2 unpackHalf2x16(uint v)", "The reverse of packHalf2x16."),
    // Geometric
    "length": ("float length(genType x)", "The length of vector x: √(x · x)."),
    "distance": ("float distance(genType p0, genType p1)", "The distance between two points: length(p0 − p1)."),
    "dot": ("float dot(genType x, genType y)", "The dot product: x[0]·y[0] + x[1]·y[1] + …"),
    "cross": ("vec3 cross(vec3 x, vec3 y)", "The cross product of two 3-vectors."),
    "normalize": ("genType normalize(genType x)", "A vector in the direction of x with length 1."),
    "faceforward": ("genType faceforward(genType N, genType I, genType Nref)", "N if dot(Nref, I) < 0, otherwise −N: turns a normal to face the viewer."),
    "reflect": ("genType reflect(genType I, genType N)", "The reflection of incident vector I off a surface with normal N: I − 2 · dot(N, I) · N. N should be normalized."),
    "refract": ("genType refract(genType I, genType N, float eta)", "The refraction of I through a surface with normal N and ratio of indices eta; zero on total internal reflection. I and N should be normalized."),
    // Matrix
    "matrixCompMult": ("mat matrixCompMult(mat x, mat y)", "Component-wise product of two matrices — not the linear-algebra product, which is x * y."),
    "outerProduct": ("matN outerProduct(vecN c, vecM r)", "The matrix c · rᵀ: column vector c times row vector r."),
    "transpose": ("mat transpose(mat m)", "The transpose of m."),
    "determinant": ("float determinant(mat m)", "The determinant of a square matrix."),
    "inverse": ("mat inverse(mat m)", "The inverse of a square matrix. Undefined if m is singular or poorly conditioned."),
    // Vector relational
    "lessThan": ("bvec lessThan(vec x, vec y)", "Component-wise x < y."),
    "lessThanEqual": ("bvec lessThanEqual(vec x, vec y)", "Component-wise x ≤ y."),
    "greaterThan": ("bvec greaterThan(vec x, vec y)", "Component-wise x > y."),
    "greaterThanEqual": ("bvec greaterThanEqual(vec x, vec y)", "Component-wise x ≥ y."),
    "equal": ("bvec equal(vec x, vec y)", "Component-wise x == y."),
    "notEqual": ("bvec notEqual(vec x, vec y)", "Component-wise x != y."),
    "any": ("bool any(bvec x)", "True if any component of x is true."),
    "all": ("bool all(bvec x)", "True only if every component of x is true."),
    "not": ("bvec not(bvec x)", "The component-wise logical complement of x."),
    // Integer
    "uaddCarry": ("genUType uaddCarry(highp genUType x, highp genUType y, out lowp genUType carry)", "x + y modulo 2³², with the carry (0 or 1) written to carry."),
    "usubBorrow": ("genUType usubBorrow(highp genUType x, highp genUType y, out lowp genUType borrow)", "x − y, with 1 written to borrow when y > x."),
    "umulExtended": ("void umulExtended(highp genUType x, highp genUType y, out highp genUType msb, out highp genUType lsb)", "The 64-bit product of two 32-bit unsigned integers, split into its high and low halves."),
    "imulExtended": ("void imulExtended(highp genIType x, highp genIType y, out highp genIType msb, out highp genIType lsb)", "The 64-bit product of two 32-bit signed integers, split into its high and low halves."),
    "bitfieldExtract": ("genIType bitfieldExtract(genIType value, int offset, int bits)", "Bits [offset, offset + bits) of value, in the low bits of the result; sign-extended for signed types."),
    "bitfieldInsert": ("genIType bitfieldInsert(genIType base, genIType insert, int offset, int bits)", "base with bits [offset, offset + bits) replaced by the low bits of insert."),
    "bitfieldReverse": ("genIType bitfieldReverse(highp genIType value)", "value with its bits reversed."),
    "bitCount": ("genIType bitCount(genIType value)", "The number of one bits in value."),
    "findLSB": ("genIType findLSB(genIType value)", "The index of the lowest one bit, or −1 if value is zero."),
    "findMSB": ("genIType findMSB(highp genIType value)", "The index of the highest one bit (for a negative number, the highest zero bit), or −1."),
    // Texture
    "texture": ("gvec4 texture(gsampler2D sampler, vec2 P [, float bias])\nfloat texture(sampler2DShadow sampler, vec3 P [, float bias])",
                "Samples the texture bound to sampler at coordinate P, with filtering and implicit level of detail (from derivatives, so only in fragment shaders, or with an explicit lod variant elsewhere)."),
    "textureSize": ("ivec2 textureSize(gsampler2D sampler, int lod)", "The size of one level of the texture, in texels."),
    "textureQueryLod": ("vec2 textureQueryLod(gsampler2D sampler, vec2 P)", "Which mipmap level(s) a lookup at P would use: x is the level accessed, y the computed level of detail."),
    "textureQueryLevels": ("int textureQueryLevels(gsampler2D sampler)", "The number of mipmap levels in the texture."),
    "textureSamples": ("int textureSamples(gsampler2DMS sampler)", "The number of samples per texel of a multisample texture."),
    "textureLod": ("gvec4 textureLod(gsampler2D sampler, vec2 P, float lod)", "Samples at P from an explicit level of detail; works in any stage."),
    "textureOffset": ("gvec4 textureOffset(gsampler2D sampler, vec2 P, ivec2 offset [, float bias])", "Like texture, with a constant texel offset added to the coordinate."),
    "texelFetch": ("gvec4 texelFetch(gsampler2D sampler, ivec2 P, int lod)", "Reads one texel at integer coordinate P from level lod, with no filtering or wrapping."),
    "texelFetchOffset": ("gvec4 texelFetchOffset(gsampler2D sampler, ivec2 P, int lod, ivec2 offset)", "Like texelFetch, with a constant offset."),
    "textureProj": ("gvec4 textureProj(gsampler2D sampler, vec3 P [, float bias])", "Projective lookup: the coordinate is P.xy divided by P's last component."),
    "textureLodOffset": ("gvec4 textureLodOffset(gsampler2D sampler, vec2 P, float lod, ivec2 offset)", "An explicit-lod lookup with a constant offset."),
    "textureGrad": ("gvec4 textureGrad(gsampler2D sampler, vec2 P, vec2 dPdx, vec2 dPdy)", "A lookup with explicit derivatives, which choose the level of detail."),
    "textureGradOffset": ("gvec4 textureGradOffset(gsampler2D sampler, vec2 P, vec2 dPdx, vec2 dPdy, ivec2 offset)", "textureGrad with a constant offset."),
    "textureGather": ("gvec4 textureGather(gsampler2D sampler, vec2 P [, int comp])", "The four texels a bilinear filter would use, one component (comp, default x) of each, without filtering."),
    "textureGatherOffset": ("gvec4 textureGatherOffset(gsampler2D sampler, vec2 P, ivec2 offset [, int comp])", "textureGather with an offset."),
    // Images
    "imageLoad": ("gvec4 imageLoad(gimage2D image, ivec2 P)", "Reads the texel at integer coordinate P of an image."),
    "imageStore": ("void imageStore(gimage2D image, ivec2 P, gvec4 data)", "Writes data to the texel at P of an image."),
    "imageSize": ("ivec2 imageSize(gimage2D image)", "The size of the image."),
    "imageSamples": ("int imageSamples(gimage2DMS image)", "The number of samples per texel of a multisample image."),
    "imageAtomicAdd": ("uint imageAtomicAdd(uimage2D image, ivec2 P, uint data)", "Atomically adds data to the texel at P; returns its value before."),
    "imageAtomicMin": ("uint imageAtomicMin(uimage2D image, ivec2 P, uint data)", "Atomically keeps the minimum of the texel and data; returns the value before."),
    "imageAtomicMax": ("uint imageAtomicMax(uimage2D image, ivec2 P, uint data)", "Atomically keeps the maximum of the texel and data; returns the value before."),
    "imageAtomicAnd": ("uint imageAtomicAnd(uimage2D image, ivec2 P, uint data)", "Atomic bitwise AND into the texel; returns the value before."),
    "imageAtomicOr": ("uint imageAtomicOr(uimage2D image, ivec2 P, uint data)", "Atomic bitwise OR into the texel; returns the value before."),
    "imageAtomicXor": ("uint imageAtomicXor(uimage2D image, ivec2 P, uint data)", "Atomic bitwise XOR into the texel; returns the value before."),
    "imageAtomicExchange": ("uint imageAtomicExchange(uimage2D image, ivec2 P, uint data)", "Atomically replaces the texel with data; returns the value before."),
    "imageAtomicCompSwap": ("uint imageAtomicCompSwap(uimage2D image, ivec2 P, uint compare, uint data)", "Atomically writes data if the texel equals compare; returns the value before."),
    // Atomics and counters
    "atomicCounter": ("uint atomicCounter(atomic_uint c)", "The counter's current value."),
    "atomicCounterIncrement": ("uint atomicCounterIncrement(atomic_uint c)", "Atomically increments the counter; returns the value before."),
    "atomicCounterDecrement": ("uint atomicCounterDecrement(atomic_uint c)", "Atomically decrements the counter; returns the value after."),
    "atomicAdd": ("uint atomicAdd(inout uint mem, uint data)\nint atomicAdd(inout int mem, int data)", "Atomically adds data to mem (a buffer or shared variable); returns the value before."),
    "atomicMin": ("uint atomicMin(inout uint mem, uint data)", "Atomically keeps the minimum of mem and data; returns the value before."),
    "atomicMax": ("uint atomicMax(inout uint mem, uint data)", "Atomically keeps the maximum of mem and data; returns the value before."),
    "atomicAnd": ("uint atomicAnd(inout uint mem, uint data)", "Atomic bitwise AND into mem; returns the value before."),
    "atomicOr": ("uint atomicOr(inout uint mem, uint data)", "Atomic bitwise OR into mem; returns the value before."),
    "atomicXor": ("uint atomicXor(inout uint mem, uint data)", "Atomic bitwise XOR into mem; returns the value before."),
    "atomicExchange": ("uint atomicExchange(inout uint mem, uint data)", "Atomically replaces mem with data; returns the value before."),
    "atomicCompSwap": ("uint atomicCompSwap(inout uint mem, uint compare, uint data)", "Atomically writes data to mem if it equals compare; returns the value before."),
    // Barriers
    "barrier": ("void barrier()", "Waits until every invocation of the work group (compute) or patch (tessellation control) reaches this point."),
    "memoryBarrier": ("void memoryBarrier()", "Orders this invocation's memory writes: those before it are visible to other invocations before those after it."),
    "memoryBarrierShared": ("void memoryBarrierShared()", "memoryBarrier for shared variables only."),
    "memoryBarrierImage": ("void memoryBarrierImage()", "memoryBarrier for images only."),
    "memoryBarrierBuffer": ("void memoryBarrierBuffer()", "memoryBarrier for buffer variables only."),
    "groupMemoryBarrier": ("void groupMemoryBarrier()", "memoryBarrier, as seen by invocations of the same work group only."),
    // Derivatives
    "dFdx": ("genType dFdx(genType p)", "How fast p changes across the screen in x, from neighbouring fragments. Fragment shaders only."),
    "dFdy": ("genType dFdy(genType p)", "How fast p changes across the screen in y. Fragment shaders only."),
    "fwidth": ("genType fwidth(genType p)", "abs(dFdx(p)) + abs(dFdy(p)): how much p changes per pixel, for antialiasing edges."),
    "dFdxFine": ("genType dFdxFine(genType p)", "dFdx from this fragment and its immediate neighbour."),
    "dFdyFine": ("genType dFdyFine(genType p)", "dFdy from this fragment and its immediate neighbour."),
    "dFdxCoarse": ("genType dFdxCoarse(genType p)", "dFdx that may be shared across a 2×2 quad: cheaper, coarser."),
    "dFdyCoarse": ("genType dFdyCoarse(genType p)", "dFdy that may be shared across a 2×2 quad: cheaper, coarser."),
    "fwidthFine": ("genType fwidthFine(genType p)", "fwidth from the fine derivatives."),
    "fwidthCoarse": ("genType fwidthCoarse(genType p)", "fwidth from the coarse derivatives."),
    "interpolateAtCentroid": ("genType interpolateAtCentroid(genType interpolant)", "The input interpolated at the pixel's centroid."),
    "interpolateAtSample": ("genType interpolateAtSample(genType interpolant, int sample)", "The input interpolated at one sample's position."),
    "interpolateAtOffset": ("genType interpolateAtOffset(genType interpolant, vec2 offset)", "The input interpolated at an offset from the pixel's centre."),
    // Geometry
    "EmitVertex": ("void EmitVertex()", "Geometry shaders: emits the current output values as a vertex of the current primitive."),
    "EndPrimitive": ("void EndPrimitive()", "Geometry shaders: ends the current primitive and starts a new one."),
    "EmitStreamVertex": ("void EmitStreamVertex(int stream)", "EmitVertex, on vertex stream stream."),
    "EndStreamPrimitive": ("void EndStreamPrimitive(int stream)", "EndPrimitive, on vertex stream stream."),
    // Extensions
    "nonuniformEXT": ("T nonuniformEXT(T value)", "Marks an index that may differ between invocations (GL_EXT_nonuniform_qualifier), so indexing an array of descriptors with it is valid."),
    "subpassLoad": ("gvec4 subpassLoad(gsubpassInput subpass)", "Reads this fragment's value of an input attachment (Vulkan)."),
    "traceRayEXT": ("void traceRayEXT(accelerationStructureEXT topLevel, uint rayFlags, uint cullMask, uint sbtOffset, uint sbtStride, uint missIndex, vec3 origin, float tMin, vec3 direction, float tMax, int payload)",
                    "Traces a ray through the acceleration structure; hit and miss shaders write into the payload at location payload."),
    "reportIntersectionEXT": ("bool reportIntersectionEXT(float hitT, uint hitKind)", "Intersection shaders: reports a hit at hitT; true if it was accepted."),
    "executeCallableEXT": ("void executeCallableEXT(uint sbtIndex, int callable)", "Runs a callable shader from the shader binding table."),
    "SetMeshOutputsEXT": ("void SetMeshOutputsEXT(uint vertexCount, uint primitiveCount)", "Mesh shaders: how many vertices and primitives this work group emits."),
    "EmitMeshTasksEXT": ("void EmitMeshTasksEXT(uint x, uint y, uint z)", "Task shaders: launches an x·y·z grid of mesh shader work groups."),
]

// MARK: - Variables

private let variableDocs: [String: (String, String)] = [
    "gl_Position": ("out vec4 gl_Position", "The vertex's position in clip space, written by the last vertex-processing stage."),
    "gl_PointSize": ("out float gl_PointSize", "The size of a point primitive, in pixels."),
    "gl_ClipDistance": ("out float gl_ClipDistance[]", "Distances to user clip planes; a vertex with a negative distance is clipped."),
    "gl_CullDistance": ("out float gl_CullDistance[]", "Like gl_ClipDistance, but culls the whole primitive when all its vertices are negative."),
    "gl_VertexIndex": ("in int gl_VertexIndex", "Vulkan: the index of the vertex being processed, including the base vertex."),
    "gl_InstanceIndex": ("in int gl_InstanceIndex", "Vulkan: the index of the instance being drawn, including the base instance."),
    "gl_VertexID": ("in int gl_VertexID", "OpenGL: the index of the vertex being processed."),
    "gl_InstanceID": ("in int gl_InstanceID", "OpenGL: the index of the instance being drawn, from 0."),
    "gl_BaseVertex": ("in int gl_BaseVertex", "The base vertex of the draw call."),
    "gl_BaseInstance": ("in int gl_BaseInstance", "The base instance of the draw call."),
    "gl_DrawID": ("in int gl_DrawID", "Which draw of a multi-draw call this is."),
    "gl_FragCoord": ("in vec4 gl_FragCoord", "The fragment's window position: x and y in pixels (centres at .5), z its depth, w 1/w_clip."),
    "gl_FrontFacing": ("in bool gl_FrontFacing", "True if the fragment belongs to a front-facing primitive."),
    "gl_PointCoord": ("in vec2 gl_PointCoord", "Where in a point primitive this fragment is, from 0 to 1."),
    "gl_FragDepth": ("out float gl_FragDepth", "The fragment's depth, when the shader sets it rather than taking gl_FragCoord.z."),
    "gl_SampleID": ("in int gl_SampleID", "The sample being shaded; using it makes the shader run per sample."),
    "gl_SamplePosition": ("in vec2 gl_SamplePosition", "Where in the pixel the sample is, from 0 to 1."),
    "gl_SampleMask": ("out int gl_SampleMask[]", "Which samples the fragment covers, as written by the shader."),
    "gl_HelperInvocation": ("in bool gl_HelperInvocation", "True for a fragment run only to compute derivatives for its neighbours; its writes are discarded."),
    "gl_FragColor": ("out vec4 gl_FragColor", "Legacy OpenGL: the fragment's colour. Removed from core profiles; declare an out variable."),
    "gl_FragData": ("out vec4 gl_FragData[]", "Legacy OpenGL: the colours of several draw buffers. Removed from core profiles."),
    "gl_PrimitiveID": ("in int gl_PrimitiveID", "The index of the current primitive in the draw call."),
    "gl_Layer": ("out int gl_Layer", "Which layer of a layered framebuffer the primitive goes to."),
    "gl_ViewportIndex": ("out int gl_ViewportIndex", "Which viewport the primitive goes to."),
    "gl_InvocationID": ("in int gl_InvocationID", "Which invocation this is: of a geometry shader instance, or the output vertex of a tessellation control shader."),
    "gl_TessCoord": ("in vec3 gl_TessCoord", "Tessellation evaluation: where in the patch this vertex is."),
    "gl_TessLevelOuter": ("patch out float gl_TessLevelOuter[4]", "How finely the patch's edges are subdivided."),
    "gl_TessLevelInner": ("patch out float gl_TessLevelInner[2]", "How finely the patch's inside is subdivided."),
    "gl_PatchVerticesIn": ("in int gl_PatchVerticesIn", "The number of vertices in the input patch."),
    "gl_GlobalInvocationID": ("in uvec3 gl_GlobalInvocationID", "This invocation's position in the whole dispatch: gl_WorkGroupID · gl_WorkGroupSize + gl_LocalInvocationID."),
    "gl_LocalInvocationID": ("in uvec3 gl_LocalInvocationID", "This invocation's position within its work group."),
    "gl_WorkGroupID": ("in uvec3 gl_WorkGroupID", "Which work group of the dispatch this is."),
    "gl_LocalInvocationIndex": ("in uint gl_LocalInvocationIndex", "gl_LocalInvocationID flattened to one index."),
    "gl_NumWorkGroups": ("in uvec3 gl_NumWorkGroups", "How many work groups the dispatch has."),
    "gl_WorkGroupSize": ("const uvec3 gl_WorkGroupSize", "The work group's size, from layout(local_size_x = …)."),
    "gl_in": ("in gl_PerVertex { … } gl_in[]", "The input vertices of a geometry or tessellation shader."),
    "gl_out": ("out gl_PerVertex { … } gl_out[]", "The output vertices of a tessellation control shader."),
    "gl_LaunchIDEXT": ("in uvec3 gl_LaunchIDEXT", "Ray tracing: which ray of the traceRaysKHR launch this is."),
    "gl_LaunchSizeEXT": ("in uvec3 gl_LaunchSizeEXT", "Ray tracing: the size of the launch."),
    "gl_WorldRayOriginEXT": ("in vec3 gl_WorldRayOriginEXT", "Ray tracing: the ray's origin in world space."),
    "gl_WorldRayDirectionEXT": ("in vec3 gl_WorldRayDirectionEXT", "Ray tracing: the ray's direction in world space."),
    "gl_HitTEXT": ("in float gl_HitTEXT", "Ray tracing: the distance along the ray to the current hit."),
    "gl_PrimitiveTriangleIndicesEXT": ("out uvec3 gl_PrimitiveTriangleIndicesEXT[]", "Mesh shaders: the vertex indices of each output triangle."),
    "gl_MeshVerticesEXT": ("out gl_MeshPerVertexEXT { … } gl_MeshVerticesEXT[]", "Mesh shaders: the output vertices."),
    "gl_MeshPrimitivesEXT": ("perprimitiveEXT out gl_MeshPerPrimitiveEXT { … } gl_MeshPrimitivesEXT[]", "Mesh shaders: per-primitive outputs."),
]

// MARK: - Types

private let scalarNames = ["": "float", "d": "double", "b": "bool", "i": "int", "u": "uint"]

private func typeDoc(_ word: String) -> BuiltinDoc? {
    let scalars = ["void": "No value: a function that returns nothing.",
                   "bool": "A boolean: true or false.", "int": "A 32-bit signed integer.",
                   "uint": "A 32-bit unsigned integer.", "float": "A 32-bit floating-point number.",
                   "double": "A 64-bit floating-point number."]
    if let summary = scalars[word] { return BuiltinDoc(signatures: [word], summary: summary) }
    // vecN, dvecN, bvecN, ivecN, uvecN
    for (prefix, scalar) in scalarNames {
        if word.hasPrefix(prefix + "vec"), let n = Int(word.dropFirst(prefix.count + 3)), (2...4).contains(n) {
            func names(_ all: [String]) -> String { all.prefix(n).joined(separator: ", ") }
            return BuiltinDoc(signatures: [word],
                              summary: "A vector of \(n) \(scalar)s; components \(names(["x", "y", "z", "w"])) "
                                  + "(also \(names(["r", "g", "b", "a"])) and \(names(["s", "t", "p", "q"]))).")
        }
    }
    // matN, matNxM, dmat…
    for (prefix, scalar) in [("", "float"), ("d", "double")] where word.hasPrefix(prefix + "mat") {
        let shape = word.dropFirst(prefix.count + 3)
        let parts = shape.split(separator: "x").compactMap { Int($0) }
        if parts.count == 1, (2...4).contains(parts[0]) {
            return BuiltinDoc(signatures: [word], summary: "A \(parts[0])×\(parts[0]) matrix of \(scalar)s, stored by column.")
        }
        if parts.count == 2, parts.allSatisfy({ (2...4).contains($0) }) {
            return BuiltinDoc(signatures: [word],
                              summary: "A matrix of \(scalar)s with \(parts[0]) columns and \(parts[1]) rows.")
        }
    }
    if let kind = opaqueKind(word) { return BuiltinDoc(signatures: [word], summary: kind) }
    return nil
}

/// Samplers, textures and images, read from their names.
private func opaqueKind(_ word: String) -> String? {
    var rest = Substring(word)
    var element = "floating-point"
    if rest.hasPrefix("isampler") || rest.hasPrefix("iimage") || rest.hasPrefix("isubpass") { element = "signed integer"; rest = rest.dropFirst() }
    if rest.hasPrefix("usampler") || rest.hasPrefix("uimage") || rest.hasPrefix("usubpass") { element = "unsigned integer"; rest = rest.dropFirst() }
    let what: String
    if rest.hasPrefix("sampler") {
        what = "A handle to a texture and how to sample it"
        rest = rest.dropFirst("sampler".count)
        if rest.isEmpty { return "A sampler on its own (Vulkan): filtering and wrapping, to combine with a texture." }
    } else if rest.hasPrefix("image") {
        what = "A handle to an image to read and write texels of (imageLoad, imageStore)"
        rest = rest.dropFirst("image".count)
    } else if rest.hasPrefix("texture") {
        what = "A texture on its own (Vulkan), to combine with a sampler"
        rest = rest.dropFirst("texture".count)
    } else if rest.hasPrefix("subpassInput") {
        return "An input attachment (Vulkan): this fragment's \(element) value from an earlier subpass, read with subpassLoad."
    } else {
        let others = ["atomic_uint": "An atomic counter: a uint updated with atomicCounterIncrement and friends.",
                      "accelerationStructureEXT": "Ray tracing: the scene's acceleration structure, to trace rays through.",
                      "rayQueryEXT": "Ray query: a ray traced inline, stepped through with rayQueryProceedEXT."]
        return others[word]
    }
    let shapes = ["1D": "1D", "2D": "2D", "3D": "3D", "Cube": "cube-map", "2DRect": "rectangle",
                  "Buffer": "buffer", "2DMS": "multisample 2D", "1DArray": "1D array", "2DArray": "2D array",
                  "CubeArray": "cube-map array", "2DMSArray": "multisample 2D array"]
    var shape = String(rest)
    let shadow = shape.hasSuffix("Shadow")
    if shadow { shape = String(shape.dropLast("Shadow".count)) }
    guard let name = shapes[shape] else { return nil }
    return "\(what), for a \(name) texture of \(element) texels" + (shadow ? ", compared against a depth reference." : ".")
}
