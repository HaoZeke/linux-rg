// SPDX-License-Identifier: GPL-2.0

//! Runs the EDID scrubber of patch 0071 on the EDID of `make-edid`, on blocks
//! that are wrong on purpose, and on random ones.
//!
//! `scripts/linux-rg-edid-scrub-selftest` builds this against `kernel.rs`.

#[path = "rg_edid_scrub.rs"]
mod rg_edid_scrub;

const EINVAL: i32 = -22;

fn scrub(edid: &mut [u8], names: bool) -> i32 {
    // SAFETY: The pointer and the length are those of a mutable slice.
    unsafe { rg_edid_scrub::rg_edid_scrub(edid.as_mut_ptr(), edid.len(), names) }
}

fn sum(data: &[u8]) -> u8 {
    data.iter().fold(0, |sum, byte| sum.wrapping_add(*byte))
}

/// Sets the last byte so that the sum is 0.
fn seal(data: &mut [u8]) {
    let last = data.len() - 1;
    data[last] = 0u8.wrapping_sub(sum(&data[..last]));
}

fn has(data: &[u8], needle: &[u8]) -> bool {
    data.windows(needle.len()).any(|window| window == needle)
}

/// The base block of `sample` with `extensions` after it.
fn with_extensions(sample: &[u8], extensions: &[[u8; 128]]) -> Vec<u8> {
    let mut edid = sample[..128].to_vec();
    edid[126] = extensions.len() as u8;
    seal(&mut edid);
    edid.extend(extensions.iter().flatten());
    edid
}

fn cta(revision: u8, timings: u8, data: &[u8]) -> [u8; 128] {
    let mut block = [0; 128];
    block[..4].copy_from_slice(&[0x02, revision, timings, 0]);
    block[4..4 + data.len()].copy_from_slice(data);
    seal(&mut block);
    block
}

fn displayid(version: u8, data: &[u8]) -> [u8; 128] {
    let mut block = [0; 128];
    block[..5].copy_from_slice(&[0x70, version, data.len() as u8, 3, 0]);
    block[5..5 + data.len()].copy_from_slice(data);
    seal(&mut block[1..6 + data.len()]);
    seal(&mut block);
    block
}

/// What identifies the monitor is gone, and nothing else changed.
fn sample_is_scrubbed(sample: &[u8]) {
    let mut edid = sample.to_vec();
    assert_eq!(scrub(&mut edid, false), 0);

    let product = 256 + 8;
    assert_eq!(edid[12..18], [0, 0, 0, 0, 0, 30]);
    assert_eq!(edid[product + 5..product + 11], [0, 0, 0, 0, 0, 20]);
    assert!(edid.chunks(128).all(|block| sum(block) == 0));
    let section = 256 + 1..256 + 6 + usize::from(sample[256 + 2]);
    assert_eq!(sum(&sample[section.clone()]), 0);
    assert_eq!(sum(&edid[section]), 0);

    let secrets: [&[u8]; 8] = [
        &0xdead_beef_u32.to_le_bytes(),
        &0xcafe_f00d_u32.to_le_bytes(),
        b"SECRET-9981",
        b"BATCH-77-XY",
        b"CTA-SN-4711",
        b"DID-SN-0815",
        &[0x5e, 0xc2, 0xe7],
        &[0xaa, 0xbb, 0xcc],
    ];
    for secret in secrets {
        assert!(has(sample, secret), "the sample has no {secret:x?}");
        assert!(!has(&edid, secret), "{secret:x?} is still there");
    }

    let find = |needle: &[u8]| {
        sample
            .windows(needle.len())
            .position(|w| w == needle)
            .unwrap()
    };
    let mut allowed = vec![
        12..18,
        127..128,
        255..256,
        383..384,
        product + 5..product + 11,
    ];
    allowed.push(256 + 5 + usize::from(sample[256 + 2])..256 + 6 + usize::from(sample[256 + 2]));
    for (text, len) in [
        (&b"SECRET-9981"[..], 13),
        (b"BATCH-77-XY", 13),
        (b"CTA-SN-4711", 13),
        (b"DID-SN-0815", 11),
        (&[0x5e, 0xc2, 0xe7], 16),
    ] {
        allowed.push(find(text)..find(text) + len);
    }
    for (offset, (old, new)) in sample.iter().zip(&edid).enumerate() {
        assert!(
            old == new || allowed.iter().any(|range| range.contains(&offset)),
            "byte {offset} changed from {old:#x} to {new:#x}"
        );
    }

    let once = edid.clone();
    assert_eq!(scrub(&mut edid, false), 0);
    assert_eq!(once, edid, "a second run changes something");
}

fn names_go_when_asked(sample: &[u8]) {
    let mut edid = sample.to_vec();
    assert_eq!(scrub(&mut edid, false), 0);
    assert!(has(&edid, b"RG-TEST-MON") && has(&edid, b"\x07RG-TEST"));

    let mut edid = sample.to_vec();
    assert_eq!(scrub(&mut edid, true), 0);
    assert!(!has(&edid, b"RG-TEST"));
    assert!(has(&edid, b"\xfc\0Display\n     "));
    assert!(edid.chunks(128).all(|block| sum(block) == 0));
}

fn bad_input_is_refused(sample: &[u8]) {
    let refused = |mut edid: Vec<u8>, what: &str| {
        let before = edid.clone();
        assert_eq!(scrub(&mut edid, false), EINVAL, "{what}");
        assert_eq!(before, edid, "{what}: the bytes changed");
    };
    refused(vec![], "nothing");
    refused(sample[..127].to_vec(), "a part of the base block");
    refused(sample[..383].to_vec(), "a part of an extension");
    refused([sample, &[0]].concat(), "a byte more than the last block");
    refused(sample[..256].to_vec(), "an extension less than counted");
    refused(vec![0; 128], "zeros");
    refused(sample.repeat(100), "more than 256 blocks");

    let mut edid = sample.to_vec();
    edid[1] = 0;
    seal(&mut edid[..128]);
    refused(edid, "a wrong header");

    let mut edid = sample.to_vec();
    edid[127] ^= 1;
    refused(edid, "a wrong checksum of the base block");
}

fn extensions(sample: &[u8]) {
    // HDMI 2.1: the base block counts one extension, and there are two.
    let mut edid = sample.to_vec();
    edid[126] = 1;
    seal(&mut edid[..128]);
    assert_eq!(scrub(&mut edid, false), 0);
    assert!(!has(&edid, b"DID-SN-0815"));

    // drm_edid.c takes a CTA-861 block with a wrong checksum. It stays wrong.
    let mut edid = sample.to_vec();
    edid[255] = edid[255].wrapping_add(7);
    assert_eq!(scrub(&mut edid, false), 0);
    assert_eq!(sum(&edid[128..256]), 7);
    assert!(!has(&edid, b"CTA-SN-4711"));

    // No timings: 0 stands for the end of the block, as in cea_db_iter_edid.
    let container = [0x75, 0x5c, 0x12, 0xca, 1, 7];
    let mut data = container.to_vec();
    data.extend([0x5a; 16]);
    for (revision, timings, left) in [(3, 0, false), (3, 26, false), (1, 26, true)] {
        let mut edid = with_extensions(sample, &[cta(revision, timings, &data)]);
        assert_eq!(scrub(&mut edid, false), 0);
        assert_eq!(has(&edid, &[0x5a; 16]), left, "{revision} {timings}");
        assert!(has(&edid, &container));
    }

    // Offsets that point outside of the block, or into its header.
    for timings in [1, 2, 3, 110, 126, 127, 128, 255] {
        let mut edid = with_extensions(sample, &[cta(3, timings, &data)]);
        assert_eq!(scrub(&mut edid, false), 0);
        assert!(edid.chunks(128).all(|block| sum(block) == 0));
    }

    // DisplayID 2.0: a tile, a container ID, and CTA-861 data in a block.
    let mut tile = vec![0x28, 0, 22];
    tile.extend([0x11; 18]);
    tile.extend([0x5a; 4]);
    let mut id = vec![0x29, 0, 16];
    id.extend([0x5b; 16]);
    let mut nested = vec![0x81, 0, 22];
    nested.extend(&container);
    nested.extend([0x5c; 16]);
    let block = displayid(0x20, &[tile, id, nested].concat());
    let mut edid = with_extensions(sample, &[block]);
    assert_eq!(scrub(&mut edid, false), 0);
    assert!(has(&edid, &[&[0x11; 18][..], &[0; 4]].concat()));
    for byte in [0x5a, 0x5b] {
        assert!(!edid[128..].contains(&byte), "{byte:#x} is still there");
    }
    assert!(!has(&edid, &[0x5c; 2]) && has(&edid, &container));
    assert_eq!(sum(&edid[129..129 + 5 + usize::from(block[2])]), 0);
    assert_eq!(sum(&edid[128..]), 0);

    // A section that claims to be longer than its block.
    let mut block = displayid(0x12, &[&[0x0a, 0, 8][..], b"SN-LONG!"].concat());
    block[2] = 200;
    seal(&mut block);
    let mut edid = with_extensions(sample, &[block]);
    assert_eq!(scrub(&mut edid, false), 0);
    assert!(!has(&edid, b"SN-LONG!"));
    assert_eq!(sum(&edid[128..]), 0);
}

/// Random extensions neither panic nor lose their sum.
fn random_blocks(sample: &[u8]) {
    let mut state = 0x2545_f491_4f6c_dd1d_u64;
    let mut next = || {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        (state >> 32) as u8
    };
    for round in 0..200_000u32 {
        let mut block: [u8; 128] = core::array::from_fn(|_| next());
        block[0] = if round % 2 == 0 { 0x02 } else { 0x70 };
        if round % 3 == 0 {
            // Few values, so that lengths fit and tags are known ones.
            for byte in &mut block[1..] {
                *byte = [0, 0, 1, 3, 11, 18, 0x20, 0x28, 0x29, 0x75, 0x81, 0xff]
                    [usize::from(*byte) % 12];
            }
        }
        let mut edid = with_extensions(sample, &[block]);
        assert_eq!(scrub(&mut edid, round % 5 == 0), 0);
        assert_eq!(sum(&edid[..128]), 0);
        assert_eq!(sum(&edid[128..]), sum(&block));
        assert_eq!(edid[128], block[0]);
    }
}

fn main() {
    let paths: Vec<_> = std::env::args_os().skip(1).collect();
    let sample = std::fs::read(&paths[0]).unwrap();
    sample_is_scrubbed(&sample);
    names_go_when_asked(&sample);
    bad_input_is_refused(&sample);
    extensions(&sample);
    random_blocks(&sample);
    println!("ok edid-scrub");
}
