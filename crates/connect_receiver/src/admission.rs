use ipnet::IpNet;
use socket2::{Domain, Protocol, Socket, Type};
use std::io;
use std::net::{IpAddr, Ipv6Addr, SocketAddr, TcpListener};

const LOCAL_RANGES: &[&str] = &[
    "127.0.0.0/8",
    "10.0.0.0/8",
    "172.16.0.0/12",
    "192.168.0.0/16",
    "169.254.0.0/16",
    "100.64.0.0/10",
    "::1/128",
    "fc00::/7",
    "fe80::/10",
];

pub struct AddressAllowlist(Vec<IpNet>);

impl AddressAllowlist {
    pub fn invalid_entry(extra: &str) -> Option<&str> {
        Self::entries(extra).find(|entry| Self::parse(entry).is_none())
    }

    pub(crate) fn entries(extra: &str) -> impl Iterator<Item = &str> {
        extra
            .split(|c: char| c.is_whitespace() || c == ',' || c == ';')
            .filter(|entry| !entry.is_empty())
    }

    fn parse(entry: &str) -> Option<IpNet> {
        entry.parse().ok().or_else(|| {
            entry
                .parse::<IpAddr>()
                .ok()
                .map(|ip| IpNet::from(ip.to_canonical()))
        })
    }

    pub fn new(extra: &str) -> Self {
        let defaults = LOCAL_RANGES.iter().map(|range| range.parse().unwrap());
        let extra = Self::entries(extra).filter_map(|entry| {
            let range = Self::parse(entry);
            if range.is_none() {
                eprintln!("Ignoring invalid Connect allowlist entry: {entry}");
            }
            range
        });
        Self(defaults.chain(extra).collect())
    }

    pub fn allows(&self, address: IpAddr) -> bool {
        let address = address.to_canonical();
        self.0.iter().any(|range| range.contains(&address))
    }
}

pub fn listen(port: u16) -> io::Result<TcpListener> {
    let socket = Socket::new(Domain::IPV6, Type::STREAM, Some(Protocol::TCP))?;
    socket.set_only_v6(false)?;
    #[cfg(unix)]
    socket.set_reuse_address(true)?;
    socket.bind(&SocketAddr::from((Ipv6Addr::UNSPECIFIED, port)).into())?;
    socket.listen(32)?;
    Ok(socket.into())
}
