// Flat app icon: the record button (white ring, red dot) on a dark tile.
import SwiftUI

let outPath = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "icon_1024.png"

struct Icon: View {
    var body: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 185, style: .continuous)
                .fill(Color(red: 0.09, green: 0.09, blue: 0.10))
                .frame(width: 824, height: 824)
            Circle().stroke(.white, lineWidth: 44).frame(width: 456, height: 456)
            Circle().fill(Color(red: 0.88, green: 0.19, blue: 0.19)).frame(width: 300, height: 300)
        }
        .frame(width: 1024, height: 1024)
    }
}

try MainActor.assumeIsolated {
    let renderer = ImageRenderer(content: Icon())
    renderer.scale = 1
    let png = NSBitmapImageRep(cgImage: renderer.cgImage!).representation(using: .png, properties: [:])!
    try png.write(to: URL(fileURLWithPath: outPath))
}
