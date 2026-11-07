// SPDX-License-Identifier: MIT
// Calls the unchanged public Linux MIT-option encoders. No firmware bytes.
#[path = "public_initdata.rs"]
#[allow(dead_code)]
mod abi;
use abi::*;
use std::{env, fs, path::Path};
const K: u64 = 0xffff_fc20_0000_0000;
fn main() {
    let args: Vec<String> = env::args().collect();
    let out = Path::new(&args[1]);
    let timestamp: u64 = args[2].parse().unwrap();
    fs::create_dir_all(out).unwrap();
    let layouts: [(u64, usize); 15] = [
        (K + 0x1a8000, 0x4000),
        (K + 0x1b0000, 0x4000),
        (K + 0x20000, 0x178000),
        (K + 0xc0788000, 0x28000),
        (K + 0x1b8000, 0x4000),
        (K + 0x1a0000, 0x4000),
        (K + 0x1c0000, 0x4000),
        (K + 0x15e0000, 0x4000),
        (K + 0x15e8000, 0x4000),
        (K + 0x1680000, 0x4000),
        (K + 0x1684000, 0x4000),
        (K + 0xc07e8000, 0x20000),
        (K + 0xc0810000, 0x20000),
        (K + 0xc0838000, 0x20000),
        (K + 0xc0860000, 0x20000),
    ];
    let mut data: Vec<Vec<u8>> = layouts.iter().map(|(_, n)| vec![0; *n]).collect();
    let shared = SharedAddresses {
        region_a: layouts[4].0,
        region_c: layouts[5].0,
        hw_data_bundle: layouts[3].0,
        hw_data_bundle_alloc: layouts[3].1,
    };
    let primary = InstanceAddresses {
        root: layouts[0].0,
        main_config: shared.hw_data_bundle + NATIVE_PRIMARY_MAIN_BUNDLE_OFFSET as u64,
        status_a: layouts[2].0 + 0xee40,
        status_b: layouts[2].0 + 0x340,
        secondary_extras: [0, 0],
    };
    let secondary = InstanceAddresses {
        root: layouts[1].0,
        main_config: shared.hw_data_bundle + NATIVE_SECONDARY_MAIN_BUNDLE_OFFSET as u64,
        status_a: layouts[2].0 + 0xc3100,
        status_b: 0,
        secondary_extras: [
            primary.status_b + PRIMARY_STATUS_B_CONFIG_OFFSET as u64,
            layouts[2].0 + 0x177400,
        ],
    };
    let aliases = std::array::from_fn(|i| G17PKsmCompletionAliases {
        low: 0x7001848000 + i as u64 * 0x28000,
        high: layouts[11 + i].0,
    });
    encode_m5_25g76_private_cluster(layouts[6].0, &mut data[2]).unwrap();
    encode_m5_25g76_hw_data(aliases, layouts[9].0, &mut data[3][..M5_25G76_HW_DATA_SIZE]).unwrap();
    encode_m5_25g76_bundle_policy(
        M5PolicyBindings {
            state: layouts[2].0 + 0x177480,
            aon_ptd: layouts[10].0,
            boot_timestamp: timestamp,
        },
        &mut data[3],
    )
    .unwrap();
    encode_region_c_for_profile(RootProfile::J813G17G25G76, &mut data[5][..REGION_C_SIZE]).unwrap();
    encode_m5_25g76_aon_ptd(&mut data[10][..M5_25G76_AON_PTD_SIZE]).unwrap();
    let views = PrimaryRegionViews {
        sentinel_high: K + 0xc07e0000,
        alias_high: [layouts[7].0, layouts[8].0],
    };
    for (i, role, inst, grid, view) in [
        (
            0,
            InstanceRole::Primary,
            &primary,
            layouts[2].0,
            Some(&views),
        ),
        (
            1,
            InstanceRole::Secondary,
            &secondary,
            layouts[2].0 + 0x1770c0,
            None,
        ),
    ] {
        let channels = derive_channel_table(
            role,
            grid,
            inst.status_a,
            inst.main_config,
            shared.hw_data_bundle,
        );
        let offset = (inst.main_config - shared.hw_data_bundle) as usize;
        encode_main_config_for_profile(
            RootProfile::J813G17G25G76,
            role,
            &shared,
            inst,
            &channels,
            view,
            &mut data[3][offset..offset + MAIN_CONFIG_SIZE],
        )
        .unwrap();
        encode_root_for_profile(
            RootProfile::J813G17G25G76,
            role,
            &shared,
            inst,
            &mut data[i][..root_size(role)],
        )
        .unwrap();
    }
    let mut manifest = String::new();
    for (i, ((va, len), bytes)) in layouts.iter().zip(data.iter()).enumerate() {
        fs::write(out.join(format!("object-{i:02}.bin")), bytes).unwrap();
        manifest += &format!("{i} {va:x} {len:x}\n");
    }
    fs::write(out.join("objects.txt"), manifest).unwrap();
    let mut maps = String::new();
    for w in M5_25G76_REGISTER_WINDOWS {
        let (pa, va, len) = w.mapped_pages().unwrap();
        maps += &format!("{pa:x} {va:x} {len:x} {}\n", w.flag);
    }
    fs::write(out.join("mmio.txt"), maps).unwrap();
    fs::write(
        out.join("aliases.txt"),
        format!(
            "7 {:x}\n8 {:x}\n11 7001848000\n12 7001870000\n13 7001898000\n14 70018c0000\n",
            REGION_VIEW_LOW_ADDRS[0], REGION_VIEW_LOW_ADDRS[1]
        ),
    )
    .unwrap();
}
