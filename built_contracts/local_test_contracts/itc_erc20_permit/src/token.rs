use crate::implementation::{
    Token as Asset, add_to_total_supply, get_allowance_key, get_balance_key,
    get_owner, remove_allowance,
};
use thruput_erc20_if::ERC20;
use thruput_sdk::signer::Signed;
use thruput_sdk::*;
use thruput_token_if::*;
use thruput_token_permit_if::{
    DeleteAllowanceGrant, PermitGrant, TokenPermit, TokenPermitError,
};

fn increment(key: StorageKey, diff: Difference) {
    non_negative_int_try_strict_inc(&key, diff)
        .unwrap_or_else(|_| throw(TokenError::TooLarge))
}

fn transfer(
    owner: &ContractAddress,
    receiver: &ContractAddress,
    diff: Difference,
) {
    increment(get_balance_key(owner), -diff);
    increment(get_balance_key(receiver), diff);
    TransferEvent::new(owner, receiver, diff).log();
}

fn adjust(
    owner: &ContractAddress,
    spender: &ContractAddress,
    diff: Difference,
) {
    increment(get_allowance_key(owner, spender), diff);
    AllowanceChangeEvent::new(owner, spender, diff).log();
}

fn delete(owner: &ContractAddress, spender: &ContractAddress) {
    AllowanceDeleteEvent::new(owner, spender, remove_allowance(owner, spender))
        .log();
}

#[contract]
impl Token for Asset {
    fn transfer(&mut self, receiver: &ContractAddress, amount: Amount) {
        transfer(&get_caller(), receiver, check_amount(amount));
    }

    fn transfer_from(
        &mut self,
        owner: &ContractAddress,
        receiver: &ContractAddress,
        amount: Amount,
    ) {
        let spender = get_caller();
        let diff = check_amount(amount);
        if owner != &spender {
            increment(get_allowance_key(owner, &spender), -diff);
        }
        transfer(owner, receiver, diff);
    }

    fn adjust_allowance(
        &mut self,
        spender: &ContractAddress,
        difference: Difference,
    ) {
        adjust(&get_caller(), spender, difference);
    }

    fn delete_allowance(&mut self, spender: &ContractAddress) {
        delete(&get_caller(), spender);
    }

    fn allowance(
        &self,
        owner: &ContractAddress,
        spender: &ContractAddress,
    ) -> Amount {
        ERC20::allowance(self, owner, spender)
    }

    fn get_balance_of(&self, addr: &ContractAddress) -> Amount {
        ERC20::get_balance_of(self, addr)
    }

    fn get_balance(&self) -> Amount {
        ERC20::get_balance(self)
    }

    fn total_supply(&self) -> Amount {
        ERC20::total_supply(self)
    }
}

#[contract]
impl TokenMint for Asset {
    fn mint(&mut self, receiver: &ContractAddress, amount: Amount) {
        ensure(get_caller() == get_owner(), TokenError::MustBeContractOwner);
        let diff = check_amount(amount);
        increment(get_balance_key(receiver), diff);
        add_to_total_supply(diff);
        MintEvent::new(receiver, diff).log();
    }
}

#[contract]
impl TokenPermit for Asset {
    fn transfer_from_signed(
        &mut self,
        grant: Signed<PermitGrant>,
        receiver: &ContractAddress,
        amount: Amount,
    ) {
        let (grant, owner) = grant.consume();
        ensure(get_caller() == grant.spender, TokenPermitError::NotSpender);
        ensure(amount <= grant.amount, TokenPermitError::ExceedsGrant);
        transfer(&owner, receiver, check_amount(amount));
    }

    fn increase_allowance_signed(&mut self, grant: Signed<PermitGrant>) {
        let (grant, owner) = grant.consume();
        adjust(&owner, &grant.spender, check_amount(grant.amount));
    }

    fn delete_allowance_signed(&mut self, grant: Signed<DeleteAllowanceGrant>) {
        let (grant, owner) = grant.consume();
        delete(&owner, &grant.spender);
    }
}
