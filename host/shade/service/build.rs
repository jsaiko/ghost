// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Compiles the lobby protocol (libgdp/proto/lobby.proto), the host channel
// to Veil (host/proto/broker.proto, gdp-spec.md §13) and the channel to
// shade-session (host/shade/proto/shade_control.proto). protox parses the
// .proto files in Rust, so building needs no protoc.
fn main() {
    let protos = ["../../../libgdp/proto/lobby.proto", "../../proto/broker.proto", "../proto/shade_control.proto"];
    let includes = ["../../../libgdp/proto", "../../proto", "../proto"];
    for p in protos {
        println!("cargo:rerun-if-changed={p}");
    }
    let fds = protox::compile(protos, includes).expect("cannot parse the protos");
    prost_build::Config::new()
        .compile_fds(fds)
        .expect("cannot generate the protos' Rust types");
}
