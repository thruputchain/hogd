use groundhog_shielded_demo::{
    account::{spending_key, Account},
    relayable,
};
use orchard::{
    keys::{FullViewingKey, Scope},
    Address,
};
use std::{
    fs,
    io::{BufRead, Write},
    os::unix::fs::OpenOptionsExt,
};

fn save(path: &str, bytes: &[u8]) -> Result<(), Box<dyn std::error::Error>> {
    fs::OpenOptions::new()
        .create_new(true)
        .write(true)
        .mode(0o600)
        .open(path)?
        .write_all(bytes)?;
    Ok(())
}

fn run(args: &[String]) -> Result<(), Box<dyn std::error::Error>> {
    match args {
        [cmd, path] if cmd == "init" => {
            return save(path, &rand::random::<[u8; 32]>())
        }
        [cmd, path] if cmd == "relay-check" => {
            return if relayable(&fs::read(path)?) {
                Ok(())
            } else {
                Err("invalid private payment".into())
            }
        }
        _ => {}
    }
    let [cmd, keyfile, rest @ ..] = args else {
        return Err("expected command and key file".into());
    };
    let bytes = fs::read(keyfile)?;
    let key = <&[u8; 32]>::try_from(bytes.as_slice())
        .ok()
        .map(spending_key)
        .transpose()?;
    let view = if let Some(ref key) = key {
        FullViewingKey::from(key)
    } else {
        FullViewingKey::from_bytes(bytes.as_slice().try_into()?)
            .ok_or("invalid viewing key")?
    };
    let address = view.address_at(0u32, Scope::External);
    match (cmd.as_str(), rest) {
        ("export-view", [path]) => save(path, &view.to_bytes()),
        ("address", []) => {
            println!("{}", hex::encode(address.to_raw_address_bytes()));
            Ok(())
        }
        ("deposit", [amount, out]) => {
            save(out, &Account::deposit(address, amount.parse()?)?)
        }
        ("balance" | "activity", []) => {
            let account = recover(&view)?;
            if cmd == "activity" {
                for line in account.activity {
                    println!("{line}");
                }
            } else {
                let (ready, pending) = account.balance();
                println!("ready={ready} unpublished={pending}");
            }
            Ok(())
        }
        ("pay", [to, amount, out]) => {
            let key = key.ok_or("payment requires spending authority")?;
            let raw = hex::decode(to)?
                .try_into()
                .map_err(|_| "invalid recipient length")?;
            let to =
                Option::<Address>::from(Address::from_raw_address_bytes(&raw))
                    .ok_or("invalid recipient")?;
            save(out, &recover(&view)?.pay(&key, to, amount.parse()?)?)
        }
        _ => Err("invalid wallet command or arguments".into()),
    }
}

fn recover(
    view: &FullViewingKey,
) -> Result<Account, Box<dyn std::error::Error>> {
    let mut account = Account::default();
    let mut lines = std::io::stdin().lock().lines();
    while let Some(line) = lines.next() {
        let line = line?;
        if line == "end" {
            if lines.next().is_some() {
                return Err("unexpected data after end".into());
            }
            return Ok(account);
        }
        let (method, data) = line.split_once(' ').ok_or("invalid record")?;
        account.observe(view, method.parse()?, &hex::decode(data)?)?;
    }
    Err("incomplete history".into())
}

fn main() {
    if let Err(error) = run(&std::env::args().skip(1).collect::<Vec<_>>()) {
        eprintln!("{error}");
        std::process::exit(1);
    }
}
