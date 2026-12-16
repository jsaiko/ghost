// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! gdp-spec.md §3.1 frames: a u32 LE length, then one protobuf message.
//! Used on the lobby stream and on the pipes to shade-session.

use prost::Message;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};

/// §3.1's ceiling on any frame.
pub const MAX_FRAME: usize = 1 << 20;
/// §4.4: LobbyHello and AuthResponse, from a peer not yet authenticated.
pub const MAX_PRE_AUTH_FRAME: usize = 16 * 1024;

#[derive(Debug)]
pub enum FrameError {
    /// The stream ended (cleanly, or reset).
    Closed,
    TooLarge,
    Malformed,
}

pub async fn read_frame<M: Message + Default, R: AsyncRead + Unpin>(
    r: &mut R,
    max: usize,
) -> Result<M, FrameError> {
    let mut len = [0u8; 4];
    r.read_exact(&mut len).await.map_err(|_| FrameError::Closed)?;
    let len = u32::from_le_bytes(len) as usize;
    if len > max {
        return Err(FrameError::TooLarge);
    }
    let mut buf = vec![0u8; len];
    r.read_exact(&mut buf).await.map_err(|_| FrameError::Closed)?;
    M::decode(buf.as_slice()).map_err(|_| FrameError::Malformed)
}

pub fn encode_frame<M: Message>(msg: &M) -> Vec<u8> {
    let body = msg.encode_to_vec();
    let mut out = Vec::with_capacity(4 + body.len());
    out.extend_from_slice(&(body.len() as u32).to_le_bytes());
    out.extend_from_slice(&body);
    out
}

pub async fn write_frame<M: Message, W: AsyncWrite + Unpin>(w: &mut W, msg: &M) -> std::io::Result<()> {
    w.write_all(&encode_frame(msg)).await?;
    w.flush().await
}
