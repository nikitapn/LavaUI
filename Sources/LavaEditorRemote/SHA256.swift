import Foundation

/// Pure-Swift FIPS 180-4 SHA-256 for content-addressing uploaded `model.wasm`
/// modules without pulling in an extra crypto dependency.
enum ModuleSHA256 {
    private static let k: [UInt32] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ]

    static func hex(_ bytes: [UInt8]) -> String {
        var h0: UInt32 = 0x6a09e667
        var h1: UInt32 = 0xbb67ae85
        var h2: UInt32 = 0x3c6ef372
        var h3: UInt32 = 0xa54ff53a
        var h4: UInt32 = 0x510e527f
        var h5: UInt32 = 0x9b05688c
        var h6: UInt32 = 0x1f83d9ab
        var h7: UInt32 = 0x5be0cd19

        let bitLen = UInt64(bytes.count) &* 8
        let rem = (bytes.count + 9) % 64
        let padZeros = rem == 0 ? 0 : (64 - rem)
        let total = bytes.count + 1 + padZeros + 8

        var padded = [UInt8]()
        padded.reserveCapacity(total)
        padded.append(contentsOf: bytes)
        padded.append(0x80)
        if padZeros > 0 { padded.append(contentsOf: repeatElement(0, count: padZeros)) }
        for shift in stride(from: 56, through: 0, by: -8) {
            padded.append(UInt8(truncatingIfNeeded: bitLen >> shift))
        }

        var w = [UInt32](repeating: 0, count: 64)
        padded.withUnsafeBufferPointer { buf in
            let base = buf.baseAddress!
            var offset = 0
            while offset < total {
                for i in 0..<16 {
                    let p = offset + i * 4
                    w[i] = (UInt32(base[p]) << 24)
                        | (UInt32(base[p + 1]) << 16)
                        | (UInt32(base[p + 2]) << 8)
                        | UInt32(base[p + 3])
                }
                for i in 16..<64 {
                    let w15 = w[i - 15]
                    let s0 = ror(w15, 7) ^ ror(w15, 18) ^ (w15 >> 3)
                    let w2 = w[i - 2]
                    let s1 = ror(w2, 17) ^ ror(w2, 19) ^ (w2 >> 10)
                    w[i] = w[i - 16] &+ s0 &+ w[i - 7] &+ s1
                }

                var a = h0, b = h1, c = h2, d = h3
                var e = h4, f = h5, g = h6, h = h7

                for i in 0..<64 {
                    let s1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)
                    let ch = (e & f) ^ (~e & g)
                    let temp1 = h &+ s1 &+ ch &+ k[i] &+ w[i]
                    let s0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)
                    let maj = (a & b) ^ (a & c) ^ (b & c)
                    let temp2 = s0 &+ maj

                    h = g; g = f; f = e
                    e = d &+ temp1
                    d = c; c = b; b = a
                    a = temp1 &+ temp2
                }

                h0 &+= a; h1 &+= b; h2 &+= c; h3 &+= d
                h4 &+= e; h5 &+= f; h6 &+= g; h7 &+= h
                offset += 64
            }
        }

        let hexDigits = Array("0123456789abcdef".utf8)
        var out = [UInt8]()
        out.reserveCapacity(64)
        for word in [h0, h1, h2, h3, h4, h5, h6, h7] {
            for shift in stride(from: 28, through: 0, by: -4) {
                out.append(hexDigits[Int((word >> shift) & 0xF)])
            }
        }
        return String(decoding: out, as: UTF8.self)
    }

    @inline(__always)
    private static func ror(_ value: UInt32, _ bits: UInt32) -> UInt32 {
        (value >> bits) | (value << (32 - bits))
    }

    static func isValidHex(_ value: String) -> Bool {
        value.utf8.count == 64 && value.utf8.allSatisfy {
            (48...57).contains($0) || (97...102).contains($0)
        }
    }
}
