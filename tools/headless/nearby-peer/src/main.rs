// nearby-peer: the other side of Nearby's phone protocol tests (see Cargo.toml).
//   nearby-peer recv PORT DIR            listen on PORT, be visible, accept every offer into DIR
//   nearby-peer send HOST:PORT FILE...   send files to a receiver
//   nearby-peer recv-decline PORT DIR    ... decline every offer
//   nearby-peer browse                   print what mDNS finds
use rqs_lib::channel::{ChannelAction, ChannelDirection, ChannelMessage, TransferType};
use rqs_lib::{OutboundPayload, SendInfo, State, Visibility, RQS};
use std::path::PathBuf;
use tokio::sync::broadcast;

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    if std::env::var("RUST_LOG").is_err() { std::env::set_var("RUST_LOG", "INFO,mdns_sd=ERROR"); }
    tracing_subscriber::fmt::init();
    let a: Vec<String> = std::env::args().collect();
    let mode = a.get(1).cloned().unwrap_or_default();
    let (port, dir) = if mode.starts_with("recv") { (Some(a[2].parse()?), Some(PathBuf::from(&a[3]))) } else { (None, None) };
    let vis = if mode.starts_with("recv") { Visibility::Visible } else { Visibility::Invisible };
    let mut rqs = RQS::new(vis, port, dir);
    let (send, _) = rqs.run().await?;
    let mut rx = rqs.message_sender.subscribe();
    let tx = rqs.message_sender.clone();
    if mode == "browse" {
        let (dtx, mut drx) = broadcast::channel(10);
        rqs.discovery(dtx)?;
        while let Ok(e) = drx.recv().await { println!("FOUND {:?} {:?} {:?}:{:?} {:?}", e.id, e.name, e.ip, e.port, e.rtype); }
    }
    if mode == "send" {
        let files: Vec<String> = a[3..].to_vec();
        send.send(SendInfo { id: "velocity".into(), name: "Velocity".into(), addr: a[2].clone(), ob: OutboundPayload::Files(files) }).await?;
    }
    let decline = mode == "recv-decline";
    loop {
        let m: ChannelMessage = match rx.recv().await { Ok(m) => m, Err(broadcast::error::RecvError::Lagged(_)) => continue, Err(_) => break };
        if m.direction != ChannelDirection::LibToFront { continue; }
        let st = m.state.clone();
        if let Some(meta) = &m.meta {
            println!("STATE {:?} {:?} files={:?} from={:?} pin={:?} {}/{}", m.rtype, st, meta.files, meta.source.as_ref().map(|s| s.name.clone()), meta.pin_code, meta.ack_bytes, meta.total_bytes);
        } else { println!("STATE {:?} {:?}", m.rtype, st); }
        if m.rtype == Some(TransferType::Inbound) && st == Some(State::WaitingForUserConsent) {
            let action = if decline { ChannelAction::RejectTransfer } else { ChannelAction::AcceptTransfer };
            let _ = tx.send(ChannelMessage { id: m.id.clone(), direction: ChannelDirection::FrontToLib, action: Some(action), ..Default::default() });
        }
        if st == Some(State::Finished) { println!("FINISHED"); if mode == "send" { break; } }
        if st == Some(State::Rejected) || st == Some(State::Cancelled) || st == Some(State::Disconnected) {
            if mode == "send" { println!("END {:?}", st); break; }
        }
    }
    Ok(())
}
