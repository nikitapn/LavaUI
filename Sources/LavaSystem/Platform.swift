import Foundation
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

// Where Foundation or the C library differ between Linux and macOS in ways the
// code above should not have to know.

extension stat {
    /// `st_mtim`, which macOS names differently.
    package var modification: timespec {
        #if canImport(Darwin)
        st_mtimespec
        #else
        st_mtim
        #endif
    }
}

extension URL {
    /// `standardizedFileURL`, which on macOS also drops a leading `/private`:
    /// a folder in `/private/tmp` would get another name than the one
    /// `realpath`, git and language servers have for it.
    package var normalizedFileURL: URL {
        let standard = standardizedFileURL
        #if canImport(Darwin)
        if path.hasPrefix("/private/"), !standard.path.hasPrefix("/private/") {
            return URL(fileURLWithPath: "/private" + standard.path, isDirectory: hasDirectoryPath)
        }
        #endif
        return standard
    }
}

extension Process {
    /// What to run, with the arguments passed on byte for byte.
    ///
    /// Foundation on macOS decomposes accented letters in them, as for file
    /// names: `café` arrives as `cafe` and a combining accent, which is another
    /// text to ripgrep and another branch to git. There, such arguments go
    /// through bash, written in ASCII; it becomes the program, so the process
    /// id and exit status are the program's own.
    package func setCommand(_ executable: URL, _ arguments: [String]) {
        #if canImport(Darwin)
        if !arguments.allSatisfy({ $0.utf8.allSatisfy { $0 < 0x80 } }) {
            executableURL = URL(fileURLWithPath: "/bin/bash")
            self.arguments = ["-c", "exec " + ([executable.path] + arguments).map(Self.quoted).joined(separator: " ")]
            return
        }
        #endif
        executableURL = executable
        self.arguments = arguments
    }

    /// `text` as one word of a bash command, in ASCII.
    package static func quoted(_ text: String) -> String {
        var out = "$'"
        for byte in text.utf8 {
            switch byte {
            case UInt8(ascii: "'"), UInt8(ascii: "\\"):
                out += "\\" + String(UnicodeScalar(byte))
            case 0x20..<0x7f:
                out += String(UnicodeScalar(byte))
            default:
                let octal = String(byte, radix: 8)
                out += "\\" + String(repeating: "0", count: 3 - octal.count) + octal
            }
        }
        return out + "'"
    }
}
