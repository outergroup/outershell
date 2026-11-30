import Foundation

struct OverviewLayout {
    var pins: [String: [String]] = [:]
    var order: [String: [String]] = [:]
    var groups: [String] = []
    var names: [String: String] = [:]

    static func key(_ fields: [String]) -> String {
        fields.map { "\($0.utf8.count):\($0)" }.joined()
    }

    static func decode(_ data: Data) throws -> (OverviewLayout, UInt64) {
        let bytes = [UInt8](data)
        guard bytes.count >= 32, bytes.starts(with: magic) else { throw CocoaError(.fileReadCorruptFile) }
        let revision = bytes[8..<16].reversed().reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
        var reader = Reader(bytes: bytes, offset: 16)
        var layout = OverviewLayout()
        layout.pins = try reader.map { try $0.list() }
        layout.order = try reader.map { try $0.list() }
        layout.groups = try reader.list()
        layout.names = try reader.map { try $0.string() }
        guard reader.offset == bytes.count else { throw CocoaError(.fileReadCorruptFile) }
        return (layout, revision)
    }

    func encode(revision: UInt64) -> Data {
        var data = Data(Self.magic)
        withUnsafeBytes(of: revision.littleEndian) { data.append(contentsOf: $0) }
        Self.append(pins, to: &data) { Self.append($0, to: &$1) }
        Self.append(order, to: &data) { Self.append($0, to: &$1) }
        Self.append(groups, to: &data)
        Self.append(names, to: &data) { Self.append($0, to: &$1) }
        return data
    }

    private static let magic = Array("OSLAY002".utf8)

    private static func append(_ count: Int, to data: inout Data) {
        withUnsafeBytes(of: UInt32(count).littleEndian) { data.append(contentsOf: $0) }
    }

    private static func append(_ string: String, to data: inout Data) {
        append(string.utf8.count, to: &data)
        data.append(contentsOf: string.utf8)
    }

    private static func append(_ list: [String], to data: inout Data) {
        append(list.count, to: &data)
        for string in list { append(string, to: &data) }
    }

    private static func append<Value>(_ map: [String: Value],
                                      to data: inout Data,
                                      value: (Value, inout Data) -> Void) {
        append(map.count, to: &data)
        for (key, element) in map.sorted(by: { $0.key < $1.key }) {
            append(key, to: &data)
            value(element, &data)
        }
    }

    private struct Reader {
        let bytes: [UInt8]
        var offset: Int

        mutating func count() throws -> Int {
            guard bytes.count - offset >= 4 else { throw CocoaError(.fileReadCorruptFile) }
            offset += 4
            return bytes[(offset - 4)..<offset].reversed().reduce(0) { $0 << 8 | Int($1) }
        }

        mutating func string() throws -> String {
            let length = try count()
            guard bytes.count - offset >= length else { throw CocoaError(.fileReadCorruptFile) }
            let encoded = bytes[offset..<(offset + length)]
            let string = String(decoding: encoded, as: UTF8.self)
            guard string.utf8.elementsEqual(encoded) else { throw CocoaError(.fileReadCorruptFile) }
            offset += length
            return string
        }

        mutating func list() throws -> [String] {
            var values: [String] = []
            for _ in 0..<(try count()) { values.append(try string()) }
            return values
        }

        mutating func map<Value>(_ value: (inout Reader) throws -> Value) throws -> [String: Value] {
            var values: [String: Value] = [:]
            for _ in 0..<(try count()) {
                let key = try string()
                values[key] = try value(&self)
            }
            return values
        }
    }
}
