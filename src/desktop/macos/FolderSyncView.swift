import AppKit
import SwiftUI

struct FolderSyncView: View {
  @ObservedObject var model: DesktopModel
  @State private var profiles: [String] = []
  @State private var selected = ""
  @State private var name = ""
  @State private var source = ""
  @State private var peer = ""
  @State private var target = ""
  @State private var includes = ""
  @State private var excludes = ""
  @State private var saved: [String] = []

  private var fields: [String] {
    [name, source, peer, target] + filters(includes, "+") + filters(excludes, "-")
  }

  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 16) {
        HStack {
          Picker("Profile", selection: $selected) {
            Text("New profile").tag("")
            ForEach(profiles, id: \.self) { Text($0).tag($0) }
          }
          .onChange(of: selected) { _, value in load(value) }
          Button("Reload profiles", action: reload)
        }
        TextField("Profile name", text: $name)
        HStack {
          TextField("Mac source folder", text: $source)
          Button("Choose folder…", action: pick)
        }
        Picker("Android device", selection: $peer) {
          Text("Choose device").tag("")
          ForEach(model.peers, id: \.self) { Text($0).tag($0) }
        }
        TextField("Android destination name", text: $target)
        Text("Set the same destination name in Beam's Android settings.")
          .font(.caption).foregroundStyle(.secondary)
        HStack(alignment: .top, spacing: 16) {
          editor("Allow patterns", text: $includes)
          editor("Ignore patterns", text: $excludes)
        }
        HStack {
          Button("Save profile", action: save)
            .disabled(model.sending || [name, source, peer, target].contains(""))
          Button("Preview") { model.runFolder(name, preview: true) }
            .disabled(model.sending || saved != fields)
          Button("Sync now") { model.runFolder(name, preview: false) }
            .buttonStyle(.borderedProminent)
            .disabled(model.sending || saved != fields)
          Button("Cancel") { model.bridge.cancelSend() }
            .disabled(!model.syncing)
        }
        if model.syncing {
          if let progress = model.syncProgress {
            ProgressView(value: progress).accessibilityLabel("Folder sync progress")
          } else {
            ProgressView().controlSize(.small).accessibilityLabel("Folder sync progress")
          }
        }
        if !model.syncStatus.isEmpty { Text(model.syncStatus).textSelection(.enabled) }
      }.padding(24)
    }.onAppear(perform: reload)
  }

  private func filters(_ text: String, _ prefix: String) -> [String] {
    text.split(separator: "\n").map { prefix + $0 }
  }

  private func editor(_ label: String, text: Binding<String>) -> some View {
    VStack(alignment: .leading) {
      Text(label + " · one per line")
      TextEditor(text: text).font(.body.monospaced()).frame(height: 72)
        .accessibilityLabel(label)
        .overlay(RoundedRectangle(cornerRadius: 6).stroke(.quaternary))
    }
  }

  private func reload() {
    do {
      profiles = try model.bridge.folder(command: "list", arguments: [])
      if !profiles.contains(selected) { selected = profiles.first ?? "" }
      load(selected)
    } catch { model.syncStatus = error.localizedDescription }
  }

  private func load(_ value: String) {
    if value.isEmpty {
      name = ""
      source = ""
      peer = model.peers.first ?? ""
      target = ""
      includes = ""
      excludes = ""
      saved = []
      return
    }
    do {
      let data = try model.bridge.folder(command: "get", arguments: [value])
      name = value
      source = data[0]
      peer = data[1]
      target = data[2]
      includes = data.dropFirst(3).filter { $0.hasPrefix("+") }.map { String($0.dropFirst()) }
        .joined(separator: "\n")
      excludes = data.dropFirst(3).filter { $0.hasPrefix("-") }.map { String($0.dropFirst()) }
        .joined(separator: "\n")
      saved = fields
    } catch {
      saved = []
      model.syncStatus = error.localizedDescription
    }
  }

  private func save() {
    do {
      _ = try model.bridge.folder(command: "set", arguments: fields)
      profiles = try model.bridge.folder(command: "list", arguments: [])
      selected = name
      saved = fields
      model.syncStatus = "Saved \(name)."
    } catch { model.syncStatus = error.localizedDescription }
  }

  private func pick() {
    let panel = NSOpenPanel()
    panel.title = "Choose the source folder"
    panel.canChooseFiles = false
    panel.canChooseDirectories = true
    if panel.runModal() == .OK, let url = panel.url { source = url.path }
  }
}
