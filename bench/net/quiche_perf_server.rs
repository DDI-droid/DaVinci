//! A small QUICPerf adapter for Cloudflare quiche 0.30.1.
//! It serves the raw `perf` ALPN used by MsQuic's secnetperf client.

use std::collections::{HashMap, VecDeque};
use std::error::Error;
use std::fs::File;
use std::io::{self, Read};
use std::net::{SocketAddr, UdpSocket};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

const DEFAULT_LISTEN: &str = "127.0.0.1:4433";
const MAX_CONNECTIONS: usize = 32;
const MAX_STREAMS_PER_CONNECTION: usize = 256;
const EVENT_MAX_RESPONSE: u64 = 4096;
const MAX_TRACKED_CONNECTION_IDS: usize = 16;
const MAX_DATAGRAM_SIZE: usize = 1350;
const MAX_RECEIVE_BUFFER_SIZE: usize = 65_535;
const RECEIVE_CHUNK_SIZE: usize = 16 * 1024;
const HEADER_SIZE: usize = 8;
const RESPONSE_CHUNK_SIZE: usize = 16 * 1024;
const RESPONSE_BUDGET_PER_TURN: usize = 256 * 1024;
const APP_ERROR_BAD_REQUEST: u64 = 0x100;
const APP_ERROR_INTERNAL: u64 = 0x102;
const APP_ERROR_UNSUPPORTED_STREAM: u64 = 0x103;
const INITIAL_MAX_DATA: u64 = 4 * 1024 * 1024;
const INITIAL_MAX_STREAM_DATA: u64 = 1024 * 1024;

static RESPONSE_FILLER: [u8; RESPONSE_CHUNK_SIZE] = [b'Q'; RESPONSE_CHUNK_SIZE];
static EVENTS_FIRST: AtomicBool = AtomicBool::new(false);
static DEBUG_LINES: AtomicUsize = AtomicUsize::new(0);

type DynError = Box<dyn Error>;

struct Options {
    listen: SocketAddr,
    certificate: String,
    private_key: String,
    events_first: bool,
    bbr: bool,
}

struct PerfStream {
    header: [u8; HEADER_SIZE],
    header_len: usize,
    response_len: Option<u64>,
    request_fin: bool,
    response_bytes_sent: u64,
    response_queued: bool,
}

impl PerfStream {
    fn new() -> Self {
        Self {
            header: [0; HEADER_SIZE],
            header_len: 0,
            response_len: None,
            request_fin: false,
            response_bytes_sent: 0,
            response_queued: false,
        }
    }
}

struct Client {
    conn: quiche::Connection,
    initial_dcid: Vec<u8>,
    initial_peer: SocketAddr,
    connection_ids: Vec<Vec<u8>>,
    streams: HashMap<u64, PerfStream>,
    response_queue: VecDeque<u64>,
    held: Option<(Vec<u8>, SocketAddr, Instant)>,
}

impl Client {
    fn new(
        conn: quiche::Connection,
        initial_dcid: Vec<u8>,
        initial_peer: SocketAddr,
        server_scid: Vec<u8>,
    ) -> Self {
        let mut client = Self {
            conn,
            initial_dcid,
            initial_peer,
            connection_ids: vec![server_scid],
            streams: HashMap::with_capacity(MAX_STREAMS_PER_CONNECTION),
            response_queue: VecDeque::with_capacity(MAX_STREAMS_PER_CONNECTION),
            held: None,
        };
        client.remember_source_ids();
        client
    }

    fn matches_dcid(&self, dcid: &[u8], peer: SocketAddr) -> bool {
        (self.initial_peer == peer && self.initial_dcid.as_slice() == dcid)
            || self
                .connection_ids
                .iter()
                .any(|known| known.as_slice() == dcid)
    }

    fn has_any_cid(&self, cid: &[u8]) -> bool {
        self.initial_dcid.as_slice() == cid
            || self
                .connection_ids
                .iter()
                .any(|known| known.as_slice() == cid)
    }

    fn remember_source_ids(&mut self) {
        let source_ids: Vec<Vec<u8>> = self
            .conn
            .source_ids()
            .take(MAX_TRACKED_CONNECTION_IDS)
            .map(|cid| cid.as_ref().to_vec())
            .collect();

        for source_id in source_ids {
            if self.connection_ids.len() >= MAX_TRACKED_CONNECTION_IDS {
                break;
            }
            if !self.connection_ids.iter().any(|known| known == &source_id) {
                self.connection_ids.push(source_id);
            }
        }
    }
}

fn main() {
    if let Err(error) = run() {
        eprintln!("quiche_perf_server: {error}");
        std::process::exit(1);
    }
}

fn run() -> Result<(), DynError> {
    let Some(options) = parse_options()? else {
        return Ok(());
    };
    EVENTS_FIRST.store(options.events_first, Ordering::Relaxed);

    let mut config = quiche::Config::new(quiche::PROTOCOL_VERSION)?;
    config.load_cert_chain_from_pem_file(&options.certificate)?;
    config.load_priv_key_from_pem_file(&options.private_key)?;
    config.set_application_protos(&[b"perf"])?;
    config.set_cc_algorithm(if options.bbr {
        quiche::CongestionControlAlgorithm::Bbr2Gcongestion
    } else {
        quiche::CongestionControlAlgorithm::CUBIC
    });
    config.set_max_idle_timeout(60_000);
    config.set_max_recv_udp_payload_size(MAX_DATAGRAM_SIZE);
    config.set_max_send_udp_payload_size(MAX_DATAGRAM_SIZE);
    config.set_initial_max_data(INITIAL_MAX_DATA);
    config.set_initial_max_stream_data_bidi_local(INITIAL_MAX_STREAM_DATA);
    config.set_initial_max_stream_data_bidi_remote(INITIAL_MAX_STREAM_DATA);
    config.set_initial_max_stream_data_uni(64 * 1024);
    config.set_initial_max_streams_bidi(MAX_STREAMS_PER_CONNECTION as u64);
    config.set_initial_max_streams_uni(16);
    config.set_disable_active_migration(true);

    let socket = UdpSocket::bind(options.listen)?;
    let local_addr = socket.local_addr()?;
    let mut random = File::open("/dev/urandom")?;
    eprintln!(
        "quiche 0.30.1 QUICPerf server listening on {local_addr} (ALPN perf)"
    );

    run_server(socket, local_addr, &mut config, &mut random)
}

fn parse_options() -> Result<Option<Options>, DynError> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut listen = DEFAULT_LISTEN.parse::<SocketAddr>()?;
    let mut certificate = None;
    let mut private_key = None;
    let mut events_first = false;
    let mut bbr = false;
    let mut index = 0;

    while index < args.len() {
        let option = args[index].as_str();
        if option == "--help" || option == "-h" {
            print_usage();
            return Ok(None);
        }

        index += 1;
        let value = args.get(index).ok_or_else(|| {
            io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("missing value for {option}"),
            )
        })?;

        match option {
            "--listen" => listen = value.parse::<SocketAddr>()?,
            "--certificate" | "--cert" => certificate = Some(value.clone()),
            "--private-key" | "--key" => private_key = Some(value.clone()),
            "--cc" => match value.as_str() {
                "bbr" => bbr = true,
                "cubic" => bbr = false,
                other => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        format!("invalid cc {other}"),
                    )
                    .into());
                }
            },
            "--policy" => match value.as_str() {
                "events-first" => events_first = true,
                "fair" => events_first = false,
                other => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        format!("invalid policy {other}"),
                    )
                    .into());
                }
            },
            _ => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("unknown option {option}"),
                )
                .into());
            }
        }
        index += 1;
    }

    let certificate = certificate.ok_or_else(|| {
        io::Error::new(io::ErrorKind::InvalidInput, "--certificate is required")
    })?;
    let private_key = private_key.ok_or_else(|| {
        io::Error::new(io::ErrorKind::InvalidInput, "--private-key is required")
    })?;

    Ok(Some(Options {
        listen,
        certificate,
        private_key,
        events_first,
        bbr,
    }))
}

fn print_usage() {
    println!(
        "Usage: quiche_perf_server --certificate FILE --private-key FILE [options]\n\
         Options:\n\
                     --listen ADDR       UDP address to bind (default {DEFAULT_LISTEN})\n\
                     --certificate FILE PEM certificate chain\n\
                     --private-key FILE PEM private key\n\
                     --policy P          fair (default) or events-first\n\
                     --cc A              cubic (default) or bbr\n\
                     -h, --help          Print this help"
    );
}

fn run_server(
    socket: UdpSocket,
    local_addr: SocketAddr,
    config: &mut quiche::Config,
    random: &mut File,
) -> Result<(), DynError> {
    let mut clients: HashMap<Vec<u8>, Client> = HashMap::with_capacity(MAX_CONNECTIONS);
    let mut packet = [0; MAX_RECEIVE_BUFFER_SIZE];
    let mut version_packet = [0; MAX_DATAGRAM_SIZE];

    loop {
        service_expired_connections(&socket, &mut clients)?;
        clients.retain(|_, client| !client.conn.is_closed());

        let now = Instant::now();
        for client in clients.values_mut() {
            if matches!(&client.held, Some((_, _, at)) if *at <= now) {
                service_client(&socket, client)?;
            }
        }
        let timeout = clients
            .values()
            .filter_map(|client| {
                let held = client.held.as_ref().map(|(_, _, at)| at.saturating_duration_since(now));
                match (client.conn.timeout(), held) {
                    (Some(a), Some(b)) => Some(a.min(b)),
                    (a, b) => a.or(b),
                }
            })
            .min()
            .map(|timeout| {
                timeout.max(Duration::from_micros(50))
            });
        socket.set_read_timeout(timeout)?;

        match socket.recv_from(&mut packet) {
            Ok((0, _)) => continue,
            Ok((packet_len, peer)) => handle_packet(
                &socket,
                local_addr,
                &mut clients,
                config,
                random,
                &mut packet[..packet_len],
                peer,
                &mut version_packet,
            )?,
            Err(error)
                if matches!(
                    error.kind(),
                    io::ErrorKind::Interrupted
                        | io::ErrorKind::TimedOut
                        | io::ErrorKind::WouldBlock
                ) =>
            {
                continue;
            }
            Err(error) => return Err(error.into()),
        }
    }
}

fn service_expired_connections(
    socket: &UdpSocket,
    clients: &mut HashMap<Vec<u8>, Client>,
) -> io::Result<()> {
    for client in clients.values_mut() {
        if matches!(client.conn.timeout(), Some(timeout) if timeout.is_zero()) {
            client.conn.on_timeout();
            service_client(socket, client)?;
        }
    }
    Ok(())
}

fn handle_packet(
    socket: &UdpSocket,
    local_addr: SocketAddr,
    clients: &mut HashMap<Vec<u8>, Client>,
    config: &mut quiche::Config,
    random: &mut File,
    packet: &mut [u8],
    peer: SocketAddr,
    version_packet: &mut [u8],
) -> Result<(), DynError> {
    let (dcid, client_scid, packet_type, version) = {
        let header = match quiche::Header::from_slice(packet, quiche::MAX_CONN_ID_LEN) {
            Ok(header) => header,
            Err(error) => {
                debug_line(&format!(
                    "header parse failed: {error:?}, {} bytes from {peer}, first bytes {:02x?}",
                    packet.len(),
                    &packet[..packet.len().min(12)]
                ));
                return Ok(());
            }
        };

        (
            header.dcid.as_ref().to_vec(),
            header.scid.as_ref().to_vec(),
            header.ty,
            header.version,
        )
    };

    if DEBUG_LINES.load(Ordering::Relaxed) < 80 {
        debug_line(&format!(
            "datagram {} bytes from {peer}: type {packet_type:?} version {version:#x} dcid {} bytes",
            packet.len(),
            dcid.len()
        ));
    }

    let existing_key = clients
        .iter()
        .find(|(_, client)| client.matches_dcid(&dcid, peer))
        .map(|(key, _)| key.clone());

    if let Some(key) = existing_key {
        if let Some(client) = clients.get_mut(&key) {
            let recv_info = quiche::RecvInfo {
                to: local_addr,
                from: peer,
            };
            if let Err(error) = client.conn.recv(packet, recv_info) {
                eprintln!("quiche recv failed: {error:?}");
                return Ok(());
            }
            service_client(socket, client)?;
        }
        return Ok(());
    }

    if packet_type != quiche::Type::Initial {
        return Ok(());
    }

    if !quiche::version_is_supported(version) {
        let client_scid = quiche::ConnectionId::from_ref(&client_scid);
        let client_dcid = quiche::ConnectionId::from_ref(&dcid);
        let written = quiche::negotiate_version(
            &client_scid,
            &client_dcid,
            version_packet,
        )?;
        send_udp_packet(socket, &version_packet[..written], peer)?;
        return Ok(());
    }

    if clients.len() >= MAX_CONNECTIONS {
        return Ok(());
    }

    let server_cid = make_server_cid(random, clients, &dcid)?;
    let server_scid = quiche::ConnectionId::from_ref(&server_cid);
    let conn = match quiche::accept(&server_scid, None, local_addr, peer, config) {
        Ok(conn) => conn,
        Err(error) => {
            eprintln!("quiche accept failed: {error:?}");
            return Ok(());
        }
    };

    let mut client = Client::new(conn, dcid, peer, server_cid.to_vec());
    let recv_info = quiche::RecvInfo {
        to: local_addr,
        from: peer,
    };
    if let Err(error) = client.conn.recv(packet, recv_info) {
        eprintln!("quiche recv failed: {error:?}");
        return Ok(());
    }
    service_client(socket, &mut client)?;

    if !client.conn.is_closed() {
        clients.insert(server_cid.to_vec(), client);
    }
    Ok(())
}

fn make_server_cid(
    random: &mut File,
    clients: &HashMap<Vec<u8>, Client>,
    initial_dcid: &[u8],
) -> io::Result<[u8; quiche::MAX_CONN_ID_LEN]> {
    let mut cid = [0; quiche::MAX_CONN_ID_LEN];

    for _ in 0..8 {
        random.read_exact(&mut cid)?;
        if cid.as_slice() == initial_dcid {
            continue;
        }
        if clients.values().any(|client| client.has_any_cid(&cid))
        {
            continue;
        }
        return Ok(cid);
    }

    Err(io::Error::new(
        io::ErrorKind::AlreadyExists,
        "could not allocate a unique server connection ID",
    ))
}

fn debug_line(message: &str) {
    if DEBUG_LINES.fetch_add(1, Ordering::Relaxed) < 80 {
        eprintln!("{message}");
    }
}

fn service_client(socket: &UdpSocket, client: &mut Client) -> io::Result<()> {
    receive_request_streams(client);
    retire_stopped_streams(client);
    send_response_data(client);
    send_connection_packets(socket, client)?;
    client.remember_source_ids();
    if client.conn.is_draining() || client.conn.is_closed() {
        debug_line(&format!(
            "connection ending: peer_error={:?} local_error={:?}",
            client.conn.peer_error(),
            client.conn.local_error()
        ));
    }
    Ok(())
}

fn receive_request_streams(client: &mut Client) {
    let readable: Vec<u64> = client.conn.readable().collect();
    let mut input = [0; RECEIVE_CHUNK_SIZE];

    for stream_id in readable {
        match stream_id & 0x3 {
            0 => {}
            2 => {
                let _ = client.conn.stream_shutdown(
                    stream_id,
                    quiche::Shutdown::Read,
                    APP_ERROR_UNSUPPORTED_STREAM,
                );
                continue;
            }
            _ => continue,
        }

        if !client.streams.contains_key(&stream_id) {
            if client.streams.len() >= MAX_STREAMS_PER_CONNECTION {
                reject_bidi_stream(client, stream_id, APP_ERROR_BAD_REQUEST);
                continue;
            }
            client.streams.insert(stream_id, PerfStream::new());
        }

        loop {
            let result = client.conn.stream_recv(stream_id, &mut input);
            match result {
                Ok((read, fin)) => {
                    let mut malformed = false;
                    let mut response_ready = false;

                    if let Some(stream) = client.streams.get_mut(&stream_id) {
                        if stream.request_fin {
                            malformed = true;
                        } else {
                            let copy_len = (HEADER_SIZE - stream.header_len).min(read);
                            if copy_len != 0 {
                                let start = stream.header_len;
                                stream.header[start..start + copy_len]
                                    .copy_from_slice(&input[..copy_len]);
                                stream.header_len += copy_len;
                            }

                            if stream.header_len == HEADER_SIZE
                                && stream.response_len.is_none()
                            {
                                stream.response_len =
                                    Some(u64::from_be_bytes(stream.header));
                            }

                            if fin {
                                stream.request_fin = true;
                                if stream.response_len.is_some() {
                                    response_ready = true;
                                } else {
                                    malformed = true;
                                }
                            }
                        }
                    }

                    if malformed {
                        reject_bidi_stream(client, stream_id, APP_ERROR_BAD_REQUEST);
                        break;
                    }
                    if response_ready {
                        apply_priority(client, stream_id);
                        enqueue_response(client, stream_id);
                    }
                    if fin || read == 0 {
                        break;
                    }
                }
                Err(quiche::Error::Done) => break,
                Err(quiche::Error::StreamReset(error_code)) => {
                    let _ = client.conn.stream_shutdown(
                        stream_id,
                        quiche::Shutdown::Write,
                        error_code,
                    );
                    forget_stream(client, stream_id);
                    break;
                }
                Err(quiche::Error::StreamStopped(error_code)) => {
                    let _ = client.conn.stream_shutdown(
                        stream_id,
                        quiche::Shutdown::Write,
                        error_code,
                    );
                    forget_stream(client, stream_id);
                    break;
                }
                Err(error) => {
                    eprintln!("quiche stream receive failed: {error:?}");
                    let _ = client.conn.stream_shutdown(
                        stream_id,
                        quiche::Shutdown::Write,
                        APP_ERROR_INTERNAL,
                    );
                    forget_stream(client, stream_id);
                    break;
                }
            }
        }
    }
}

fn apply_priority(client: &mut Client, stream_id: u64) {
    if !EVENTS_FIRST.load(Ordering::Relaxed) {
        return;
    }
    let small = client
        .streams
        .get(&stream_id)
        .and_then(|stream| stream.response_len)
        .map_or(false, |len| len <= EVENT_MAX_RESPONSE);
    if small {
        let _ = client.conn.stream_priority(stream_id, 0, false);
    }
}

fn enqueue_response(client: &mut Client, stream_id: u64) {
    if let Some(stream) = client.streams.get_mut(&stream_id) {
        if !stream.response_queued {
            stream.response_queued = true;
            client.response_queue.push_back(stream_id);
        }
    }
}

fn forget_stream(client: &mut Client, stream_id: u64) {
    client.streams.remove(&stream_id);
    client.response_queue.retain(|queued| *queued != stream_id);
}

fn reject_bidi_stream(client: &mut Client, stream_id: u64, error_code: u64) {
    let _ = client
        .conn
        .stream_shutdown(stream_id, quiche::Shutdown::Read, error_code);
    let _ = client
        .conn
        .stream_shutdown(stream_id, quiche::Shutdown::Write, error_code);
    forget_stream(client, stream_id);
}

fn retire_stopped_streams(client: &mut Client) {
    let writable: Vec<u64> = client.conn.writable().collect();

    for stream_id in writable {
        if !client.streams.contains_key(&stream_id) {
            continue;
        }

        match client.conn.stream_capacity(stream_id) {
            Err(quiche::Error::StreamStopped(error_code)) => {
                let _ = client.conn.stream_shutdown(
                    stream_id,
                    quiche::Shutdown::Read,
                    error_code,
                );
                let _ = client.conn.stream_shutdown(
                    stream_id,
                    quiche::Shutdown::Write,
                    error_code,
                );
                forget_stream(client, stream_id);
            }
            Err(quiche::Error::InvalidStreamState(_)) => {
                forget_stream(client, stream_id);
            }
            _ => {}
        }
    }
}

fn send_response_data(client: &mut Client) {
    if !client.conn.is_established() || client.conn.is_draining() {
        return;
    }

    let mut budget = RESPONSE_BUDGET_PER_TURN;
    let initial_queue_len = client.response_queue.len();
    let mut blocked = 0;
    let mut attempts = 0;
    let max_attempts = MAX_STREAMS_PER_CONNECTION
        + RESPONSE_BUDGET_PER_TURN / RESPONSE_CHUNK_SIZE;

    while budget != 0
        && !client.response_queue.is_empty()
        && blocked < initial_queue_len
        && attempts < max_attempts
    {
        attempts += 1;
        let Some(stream_id) = client.response_queue.pop_front() else {
            break;
        };

        let response = {
            let Some(stream) = client.streams.get_mut(&stream_id) else {
                continue;
            };
            stream.response_queued = false;
            if !stream.request_fin {
                continue;
            }
            stream
                .response_len
                .map(|len| (len, stream.response_bytes_sent))
        };
        let Some((response_len, bytes_sent)) = response else {
            continue;
        };

        let is_timed = response_len == u64::MAX;
        let remaining = if is_timed {
            u64::MAX
        } else if bytes_sent <= response_len {
            response_len - bytes_sent
        } else {
            forget_stream(client, stream_id);
            continue;
        };
        let chunk_len = if is_timed {
            RESPONSE_CHUNK_SIZE
        } else {
            remaining.min(RESPONSE_CHUNK_SIZE as u64) as usize
        };
        let fin = !is_timed && remaining <= chunk_len as u64;
        let result = client
            .conn
            .stream_send(stream_id, &RESPONSE_FILLER[..chunk_len], fin);

        match result {
            Ok(written) => {
                if written > chunk_len {
                    eprintln!("quiche wrote beyond the response chunk");
                    reject_bidi_stream(client, stream_id, APP_ERROR_INTERNAL);
                    blocked = 0;
                    continue;
                }

                budget = budget.saturating_sub(written);
                let mut finished = false;
                if !is_timed {
                    if let Some(stream) = client.streams.get_mut(&stream_id) {
                        stream.response_bytes_sent =
                            stream.response_bytes_sent.saturating_add(written as u64);
                        finished = fin
                            && written == chunk_len
                            && stream.response_bytes_sent == response_len;
                    }
                }

                if finished {
                    forget_stream(client, stream_id);
                    blocked = 0;
                    continue;
                }

                enqueue_response(client, stream_id);
                if written == 0 {
                    blocked += 1;
                } else {
                    blocked = 0;
                }
            }
            Err(quiche::Error::Done) => {
                enqueue_response(client, stream_id);
                blocked += 1;
            }
            Err(quiche::Error::StreamStopped(error_code)) => {
                let _ = client.conn.stream_shutdown(
                    stream_id,
                    quiche::Shutdown::Read,
                    error_code,
                );
                let _ = client.conn.stream_shutdown(
                    stream_id,
                    quiche::Shutdown::Write,
                    error_code,
                );
                forget_stream(client, stream_id);
                blocked = 0;
            }
            Err(quiche::Error::StreamReset(_))
            | Err(quiche::Error::InvalidStreamState(_)) => {
                forget_stream(client, stream_id);
                blocked = 0;
            }
            Err(error) => {
                eprintln!("quiche stream send failed: {error:?}");
                reject_bidi_stream(client, stream_id, APP_ERROR_INTERNAL);
                blocked = 0;
            }
        }
    }
}

fn send_connection_packets(socket: &UdpSocket, client: &mut Client) -> io::Result<()> {
    let mut packet = [0; MAX_DATAGRAM_SIZE];
    let mut close_attempted = false;

    loop {
        if let Some((bytes, to, at)) = client.held.take() {
            if Instant::now() < at {
                client.held = Some((bytes, to, at));
                break;
            }
            send_udp_packet(socket, &bytes, to)?;
        }
        let (written, send_info) = match client.conn.send(&mut packet) {
            Ok(result) => result,
            Err(quiche::Error::Done) => break,
            Err(error) if !close_attempted => {
                eprintln!("quiche send failed: {error:?}");
                close_attempted = true;
                let _ = client
                    .conn
                    .close(false, APP_ERROR_INTERNAL, b"server send failure");
                continue;
            }
            Err(error) => {
                eprintln!("quiche send failed while closing: {error:?}");
                break;
            }
        };

        if send_info.at > Instant::now() {
            client.held = Some((packet[..written].to_vec(), send_info.to, send_info.at));
            break;
        }
        send_udp_packet(socket, &packet[..written], send_info.to)?;
    }

    Ok(())
}

fn send_udp_packet(
    socket: &UdpSocket,
    packet: &[u8],
    peer: SocketAddr,
) -> io::Result<()> {
    loop {
        match socket.send_to(packet, peer) {
            Ok(written) if written == packet.len() => return Ok(()),
            Ok(_) => {
                return Err(io::Error::new(
                    io::ErrorKind::WriteZero,
                    "UDP socket wrote a partial datagram",
                ));
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error),
        }
    }
}
