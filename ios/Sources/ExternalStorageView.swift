// SPDX-License-Identifier: GPL-2.0-or-later
import SwiftUI
import UniformTypeIdentifiers

struct ExternalStorageView: View {
    @ObservedObject var vm: VMViewModel
    @Environment(\.dismiss) private var dismiss
    @State private var choosingFolder = false
    @State private var capacity = 32
    @State private var pickerError: String?

    var body: some View {
        NavigationStack {
            Form {
                Section("External folder") {
                    if !vm.externalFolderName.isEmpty {
                        Label(vm.externalFolderName, systemImage: "externaldrive")
                    }
                    Text(vm.externalStorageStatus)
                        .foregroundStyle(vm.externalStorageAvailable ? Color.secondary : Color.primary)
                        .font(.footnote)
                    if vm.externalStorageBusy { ProgressView() }
                    Button("Choose folder", systemImage: "folder.badge.plus") {
                        choosingFolder = true
                    }
                    .disabled(vm.externalStorageBusy || vm.externalDiskInUse || vm.isStarting)
                    if !vm.externalFolderName.isEmpty {
                        Button("Reconnect", systemImage: "arrow.clockwise") {
                            vm.reconnectExternalStorage()
                        }
                        .disabled(vm.externalStorageBusy || vm.externalDiskInUse || vm.isStarting)
                        Button("Disconnect", systemImage: "eject") {
                            vm.disconnectExternalStorage()
                        }
                        .disabled(vm.externalStorageBusy || vm.externalDiskInUse || vm.isStarting)
                    }
                    if vm.isVMRunning && vm.externalStorageAvailable {
                        Button("Open files in Windows", systemImage: "folder") {
                            dismiss()
                            vm.openExternalFilesInWindows()
                        }
                    }
                    Text("Windows file browsing and transfer\nhttp://10.0.2.4/.henge/external/")
                        .font(.footnote)
                        .textSelection(.enabled)
                }

                Section {
                    if vm.externalDiskBytes > 0 {
                        LabeledContent("Disk capacity", value: ByteCountFormatter.string(
                            fromByteCount: Int64(vm.externalDiskBytes), countStyle: .binary))
                        Toggle("Attach at next boot", isOn: Binding(
                            get: { vm.externalDiskEnabled },
                            set: { vm.setExternalDiskEnabled($0) }
                        ))
                        .disabled(vm.externalStorageBusy || vm.externalDiskInUse || vm.isStarting)
                    } else {
                        Picker("Capacity", selection: $capacity) {
                            ForEach([8, 16, 32, 64, 128, 256], id: \.self) { size in
                                Text("\(size) GiB").tag(size)
                            }
                        }
                        Button("Create virtual disk", systemImage: "externaldrive.badge.plus") {
                            vm.prepareExternalDisk(gib: capacity)
                        }
                        .disabled(!vm.externalStorageAvailable || vm.externalStorageBusy ||
                                  vm.externalDiskInUse || vm.isStarting)
                    }
                    if vm.externalDiskStatus == 1 {
                        Label("Connected to Windows", systemImage: "checkmark.circle")
                    } else if vm.externalDiskStatus < 0 {
                        Label("Virtual disk unavailable", systemImage: "exclamationmark.triangle")
                        .foregroundStyle(.orange)
                    }
                } header: {
                    Text("Virtual NVMe disk")
                } footer: {
                    Text("Windows sees a disk backed by a file on your selected drive. Shut down Windows before unplugging it. For a new disk, run Prepare-External-Disk.cmd from WINIOSHELP inside Windows.")
                }
            }
            .navigationTitle("External storage")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
            .fileImporter(isPresented: $choosingFolder, allowedContentTypes: [.folder]) { result in
                switch result {
                case .success(let url): vm.selectExternalFolder(url)
                case .failure(let error): pickerError = error.localizedDescription
                }
            }
            .alert("External storage", isPresented: Binding(
                get: { pickerError != nil },
                set: { if !$0 { pickerError = nil } }
            )) {
                Button("OK", role: .cancel) { pickerError = nil }
            } message: {
                Text(pickerError ?? "")
            }
        }
    }
}
