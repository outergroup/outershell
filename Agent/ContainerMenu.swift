import AppKit
import Foundation

@_silgen_name("OuterShelldPerformContainerRequest")
private func OuterShelldPerformContainerRequest(_ body: UnsafePointer<UInt8>?,
                                                _ length: Int,
                                                _ responseLength: UnsafeMutablePointer<Int>?) -> UnsafeMutablePointer<UInt8>?

private typealias ChooseFolderCallback = @convention(c) () -> UnsafeMutablePointer<CChar>?

@_silgen_name("OuterShelldSetChooseFolderCallback")
private func OuterShelldSetChooseFolderCallback(_ callback: ChooseFolderCallback?)

struct MenuBarContainerApp: Equatable, Sendable {
    let workspaceID: String
    let serviceID: String
    let displayName: String
    let socketPath: String
    let url: String
    let publishedPort: Int?
}

struct MenuBarContainer: Equatable, Sendable {
    let id: String
    let name: String
    let apps: [MenuBarContainerApp]
}

enum ContainerMenuError: Error, LocalizedError {
    case failed(String)

    var errorDescription: String? {
        switch self {
        case .failed(let message):
            return message
        }
    }
}

/// The agent's view of the containers that its in-process outershelld manages:
/// the running containers' apps for the menu bar, and the folder picker that
/// container requests show.
enum ContainerMenu {
    private static let requestType: UInt16 = 35
    private static let responseType: UInt16 = 109
    private static let listOperation: UInt16 = 0
    private static let publishSocketOperation: UInt16 = 24

    private struct Snapshot: Decodable {
        struct Workspace: Decodable {
            struct App: Decodable {
                let serviceID: String
                let displayName: String?
                let socketPath: String?
                let url: String?
                let publishedPort: Int?
                let isRunning: Bool?
            }

            let id: String
            let name: String
            let state: String
            let apps: [App]?
        }

        let workspaces: [Workspace]?
    }

    private struct PublishedSocket: Decodable {
        let publishedSocketPath: String
    }

    static func installFolderPicker() {
        OuterShelldSetChooseFolderCallback(chooseFolderCallback)
    }

    static func removeFolderPicker() {
        OuterShelldSetChooseFolderCallback(nil)
    }

    /// The running containers and their running apps, sorted by name.
    static func containers() throws -> [MenuBarContainer] {
        guard let data = try perform(listOperation, workspaceID: "", arguments: nil).snapshot else { return [] }
        let snapshot = try OffsetArchive.decode(Snapshot.self, from: data)
        return (snapshot.workspaces ?? []).filter { $0.state == "running" }.map { workspace in
            let apps = (workspace.apps ?? []).filter { $0.isRunning == true }.map {
                MenuBarContainerApp(workspaceID: workspace.id,
                                    serviceID: $0.serviceID,
                                    displayName: $0.displayName ?? "",
                                    socketPath: $0.socketPath ?? "",
                                    url: $0.url ?? "",
                                    publishedPort: $0.publishedPort.flatMap { $0 > 0 ? $0 : nil })
            }
            return MenuBarContainer(id: workspace.id, name: workspace.name, apps: apps.sorted {
                $0.displayName.localizedCaseInsensitiveCompare($1.displayName) == .orderedAscending
            })
        }
    }

    /// The Outer Loop address that opens a container app: its published port, or
    /// the host socket that relays to it.
    static func url(for app: MenuBarContainerApp) throws -> URL {
        var components = URLComponents()
        components.scheme = "outerloop"
        components.host = "open-hosted-app"
        components.queryItems = [
            URLQueryItem(name: "server", value: "localhost"),
            URLQueryItem(name: "backend", value: app.serviceID),
            URLQueryItem(name: "appURL", value: pathAndQuery(app.url, socketPath: app.socketPath)),
            URLQueryItem(name: "name", value: app.displayName)
        ]
        if let port = app.publishedPort {
            components.queryItems?.append(URLQueryItem(name: "port", value: String(port)))
        } else {
            let arguments = try OffsetArchive.encodePropertyList(["socketPath": app.socketPath])
            guard let data = try perform(publishSocketOperation, workspaceID: app.workspaceID, arguments: arguments).result else {
                throw ContainerMenuError.failed("The container app's socket could not be published.")
            }
            let published = try OffsetArchive.decode(PublishedSocket.self, from: data)
            components.queryItems?.append(URLQueryItem(name: "socketPath", value: published.publishedSocketPath))
        }
        guard let url = components.url else {
            throw ContainerMenuError.failed("The container app returned an invalid address.")
        }
        return url
    }

    private static func pathAndQuery(_ rawURL: String, socketPath: String) -> String {
        let trimmed = rawURL.trimmingCharacters(in: .whitespacesAndNewlines)
        func normalized(_ value: String) -> String {
            value.isEmpty ? "/" : value.first == "/" ? value : "/" + value
        }
        if trimmed == socketPath { return "/" }
        if !socketPath.isEmpty, trimmed.hasPrefix(socketPath) {
            return normalized(String(trimmed.dropFirst(socketPath.count)))
        }
        if let components = URLComponents(string: trimmed), components.scheme != nil {
            var value = components.path.isEmpty ? "/" : components.path
            if let query = components.query, !query.isEmpty {
                value += "?\(query)"
            }
            return normalized(value)
        }
        return normalized(trimmed)
    }

    /// Runs a container request in outershelld and returns the result and
    /// snapshot archives it replied with.
    private static func perform(_ operation: UInt16, workspaceID: String,
                                arguments: Data?) throws -> (result: Data?, snapshot: Data?) {
        let workspace = Data(workspaceID.utf8), argumentData = arguments ?? Data()
        var message = Data()
        append(requestType, to: &message)
        append(operation, to: &message)
        append(UInt32(0), to: &message)
        append(UInt32(24), to: &message)
        append(UInt32(workspace.count), to: &message)
        append(UInt32(24 + workspace.count), to: &message)
        append(UInt32(argumentData.count), to: &message)
        message.append(workspace)
        message.append(argumentData)
        var length = 0
        let reply = message.withUnsafeBytes { bytes in
            OuterShelldPerformContainerRequest(bytes.bindMemory(to: UInt8.self).baseAddress, bytes.count, &length)
        }
        guard let reply else { throw ContainerMenuError.failed("Outer Shell could not run the container request.") }
        defer { free(reply) }
        let response = Data(bytes: reply, count: length)
        guard response.count >= 30, value(UInt16.self, in: response, at: 0) == responseType else {
            throw ContainerMenuError.failed("The container response was invalid.")
        }
        if value(UInt32.self, in: response, at: 2) != 0 {
            let message = reference(in: response, at: 6).flatMap { String(data: $0, encoding: .utf8) }
            throw ContainerMenuError.failed(message ?? "The container request failed.")
        }
        return (reference(in: response, at: 14), reference(in: response, at: 22))
    }

    private static func append<Integer: FixedWidthInteger>(_ value: Integer, to data: inout Data) {
        withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) }
    }

    private static func value<Integer: FixedWidthInteger>(_ type: Integer.Type, in data: Data, at offset: Int) -> Integer {
        data[data.startIndex + offset..<data.startIndex + offset + MemoryLayout<Integer>.size].reversed()
            .reduce(Integer.zero) { $0 << 8 | Integer($1) }
    }

    private static func reference(in data: Data, at offset: Int) -> Data? {
        let start = Int(value(UInt32.self, in: data, at: offset))
        let count = Int(value(UInt32.self, in: data, at: offset + 4))
        guard count > 0, start <= data.count, count <= data.count - start else { return nil }
        return data.subdata(in: data.startIndex + start..<data.startIndex + start + count)
    }
}

/// Shows the folder picker for a container request, which runs off the main
/// thread, and returns the chosen folder for outershelld to free.
private let chooseFolderCallback: ChooseFolderCallback = {
    let path = DispatchQueue.main.sync { () -> String? in
        NSApp.activate(ignoringOtherApps: true)
        let panel = NSOpenPanel()
        panel.title = "Mount Folder in Container"
        panel.message = "Choose a folder to share with this container."
        panel.prompt = "Mount"
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.canCreateDirectories = true
        return panel.runModal() == .OK ? panel.url?.path : nil
    }
    return path.flatMap { strdup($0) }
}
