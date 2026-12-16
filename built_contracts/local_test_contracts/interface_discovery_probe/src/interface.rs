use thruput_interface_discovery_if::InterfaceId;
use thruput_sdk::*;

#[contract(client = Client)]
pub trait InterfaceDiscoveryProbe {
    /// `InterfaceDiscoveryClient::supports` against `target` for Token, TokenPermit,
    /// InterfaceDiscovery and this probe's own interface, in that order: one read-only
    /// `supports_interfaces` call, in which any failure reads as unsupported.
    fn supports(target: &ContractAddress) -> (bool, bool, bool, bool);

    /// One read-only `supports_interface` call on `target`, or `None` when
    /// the call itself failed, which `supports` cannot tell from `false`.
    fn probe_interface(
        target: &ContractAddress,
        interface_id: InterfaceId,
    ) -> Option<bool>;
}
