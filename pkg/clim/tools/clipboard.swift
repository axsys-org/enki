import AppKit
import Foundation
let path = CommandLine.arguments[2]
let board = NSPasteboard.general
if CommandLine.arguments[1] == "save" {
    let items = (board.pasteboardItems ?? []).map { item -> [String: Data] in
        var value: [String: Data] = [:]
        for type in item.types { if let data = item.data(forType: type) { value[type.rawValue] = data } }
        return value
    }
    let bytes = try PropertyListSerialization.data(fromPropertyList: items, format: .binary, options: 0)
    try bytes.write(to: URL(fileURLWithPath: path), options: .atomic)
    try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: path)
} else {
    let data = try Data(contentsOf: URL(fileURLWithPath: path))
    let values = try PropertyListSerialization.propertyList(from: data, format: nil) as! [[String: Data]]
    let items = values.map { value -> NSPasteboardItem in
        let item = NSPasteboardItem()
        for (type, bytes) in value { item.setData(bytes, forType: NSPasteboard.PasteboardType(type)) }
        return item
    }
    board.clearContents()
    if !items.isEmpty { board.writeObjects(items) }
    try FileManager.default.removeItem(atPath: path)
}
