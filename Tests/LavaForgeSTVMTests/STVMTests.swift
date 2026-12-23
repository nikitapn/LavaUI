import Testing
import CLavaForgeSTVM

/// Smoke tests for the freestanding C99 register VM embedded via CLavaForgeSTVM.
@Suite("CLavaForgeSTVM")
struct STVMTests {
    /// Builds a minimal valid register-ISA `.stvm` image with a single entry function.
    private func makeModule(code: [UInt8], numLocals: UInt8, numGlobals: UInt16 = 0) -> [UInt8] {
        var bytes: [UInt8] = []
        func u16(_ v: UInt16) {
            bytes.append(UInt8(v & 0xFF))
            bytes.append(UInt8(v >> 8))
        }
        func u32(_ v: UInt32) {
            bytes.append(UInt8(v & 0xFF))
            bytes.append(UInt8((v >> 8) & 0xFF))
            bytes.append(UInt8((v >> 16) & 0xFF))
            bytes.append(UInt8((v >> 24) & 0xFF))
        }
        // stvm_header_t (24 bytes)
        u32(STVM_MAGIC)
        u16(UInt16(STVM_VERSION))
        u16(UInt16(STVM_FLAG_REGISTER))
        u16(1)                         // num_funcs
        u16(numGlobals)                // num_globals
        u16(0)                         // entry_func
        u16(0)                         // num_tags
        u32(UInt32(code.count))        // code_size
        u32(0)                         // strings_size

        // stvm_func_entry_t (16 bytes)
        u32(0)                         // code_offset
        u32(UInt32(code.count))        // code_size
        bytes.append(0)                // num_params
        bytes.append(numLocals)        // num_locals
        bytes.append(0)                // returns_value
        bytes.append(0)                // reserved
        u32(stvm_hash_name("Main"))    // name_hash

        // code
        bytes.append(contentsOf: code)
        // global initialisers
        for _ in 0..<numGlobals { u32(0) }
        return bytes
    }

    @Test("Executes register bytecode, retained globals, and syscalls")
    func executesRegisterProgram() {
        // Program:
        //   r0 = global[0]
        //   r1 = 7
        //   r0 = r0 + r1
        //   global[0] = r0
        //   SYSCALL PRINT_INT, r0
        //   RET
        let code: [UInt8] = [
            UInt8(STVM_ROP_GLD.rawValue), 0, 0, 0,
            UInt8(STVM_ROP_LDI8.rawValue), 1, 7,
            UInt8(STVM_ROP_ADD_I.rawValue), 0, 0, 1,
            UInt8(STVM_ROP_GST.rawValue), 0, 0, 0,
            UInt8(STVM_ROP_SYSCALL.rawValue), UInt8(STVM_SYS_PRINT_INT.rawValue), 0,
            UInt8(STVM_ROP_RET.rawValue),
        ]
        let image = makeModule(code: code, numLocals: 2, numGlobals: 1)

        final class Capture { var printed: [Int32] = [] }
        let cap = Capture()

        image.withUnsafeBytes { raw in
            var mod = stvm_module_t()
            let loadStatus = stvm_module_load(&mod, raw.baseAddress, raw.count)
            #expect(loadStatus == STVM_OK)

            var stack = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 32)
            var locals = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 32)
            var frames = [stvm_frame_t](repeating: stvm_frame_t(), count: 8)
            var globals = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 8)

            var vm = stvm_vm_t()
            let initStatus = stvm_init(
                &vm, &mod,
                &stack, UInt16(stack.count),
                &locals, UInt16(locals.count),
                &frames, UInt16(frames.count),
                &globals, UInt16(globals.count)
            )
            #expect(initStatus == STVM_OK)

            vm.step_limit = 1000
            vm.user = Unmanaged.passUnretained(cap).toOpaque()
            vm.syscall = { user, num, spBuf, spPtr in
                guard let user, let spBuf, let spPtr else { return 1 }
                let c = Unmanaged<Capture>.fromOpaque(user).takeUnretainedValue()
                if num == UInt8(STVM_SYS_PRINT_INT.rawValue), spPtr.pointee >= 1 {
                    spPtr.pointee &-= 1
                    c.printed.append(spBuf[Int(spPtr.pointee)].i)
                    return 0
                }
                return 1
            }

            // Run three scan cycles — global[0] should retain across calls: 7, 14, 21.
            #expect(stvm_run_entry(&vm) == STVM_OK)
            #expect(stvm_run_entry(&vm) == STVM_OK)
            #expect(stvm_run_entry(&vm) == STVM_OK)
        }

        #expect(cap.printed == [7, 14, 21])
    }

    @Test("Enforces per-tick step limit on infinite loop")
    func enforcesStepLimit() {
        // JMP -3 (infinite loop at pc=0)
        let neg3 = UInt16(bitPattern: -3)
        let code: [UInt8] = [
            UInt8(STVM_ROP_JMP.rawValue),
            UInt8(neg3 & 0xFF),
            UInt8(neg3 >> 8),
        ]
        let image = makeModule(code: code, numLocals: 1)

        image.withUnsafeBytes { raw in
            var mod = stvm_module_t()
            #expect(stvm_module_load(&mod, raw.baseAddress, raw.count) == STVM_OK)

            var stack = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 8)
            var locals = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 8)
            var frames = [stvm_frame_t](repeating: stvm_frame_t(), count: 4)
            var globals = [stvm_word_t](repeating: stvm_word_t(u: 0), count: 4)

            var vm = stvm_vm_t()
            #expect(stvm_init(&vm, &mod, &stack, 8, &locals, 8, &frames, 4, &globals, 4) == STVM_OK)
            vm.step_limit = 50
            #expect(stvm_run_entry(&vm) == STVM_ERR_STEP_LIMIT)
        }
    }
}
