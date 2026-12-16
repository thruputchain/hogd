use crate::{Client, InterfaceDiscoveryProbe};
use thruput_interface_discovery_if::{InterfaceDiscoveryClient, InterfaceId};
use thruput_sdk::*;
use thruput_token_if::TokenClient;
use thruput_token_permit_if::TokenPermitClient;

pub struct InterfaceDiscoveryProbeContract;

#[contract]
impl InterfaceDiscoveryProbe for InterfaceDiscoveryProbeContract {
    fn supports(target: &ContractAddress) -> (bool, bool, bool, bool) {
        let [token, permit, interface_discovery, probe] =
            <InterfaceDiscoveryClient as ContractClient>::new(target)
                .supports::<(
                    TokenClient,
                    TokenPermitClient,
                    InterfaceDiscoveryClient,
                    Client,
                )>();
        (token, permit, interface_discovery, probe)
    }

    fn probe_interface(
        target: &ContractAddress,
        interface_id: InterfaceId,
    ) -> Option<bool> {
        <InterfaceDiscoveryClient as ContractClient>::new(target)
            .with_read_only()
            .try_supports_interface(interface_id)
            .ok()
    }
}
