#[cxx::bridge(namespace = "croffice::fonts")]
mod ffi {
    extern "Rust" {
        fn decode_eot(input: &[u8]) -> Vec<u8>;
    }
}

fn decode_eot(input: &[u8]) -> Vec<u8> {
    if input.len() < 82 || input.len() > 16 << 20 || input[34..36] != [0x4c, 0x50] {
        return Vec::new();
    }
    let total = u32::from_le_bytes(input[..4].try_into().unwrap()) as usize;
    let payload = u32::from_le_bytes(input[4..8].try_into().unwrap()) as usize;
    if total != input.len() || payload > total - 82 {
        return Vec::new();
    }
    eotrs::decode(input).map(|face| face.data).unwrap_or_default()
}
