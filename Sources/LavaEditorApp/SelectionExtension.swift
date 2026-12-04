import Foundation

enum SelectionExtension {
    static let limit = 8 * 1024 * 1024

    struct Failure: LocalizedError {
        let message: String
        var errorDescription: String? { message }
    }
}
