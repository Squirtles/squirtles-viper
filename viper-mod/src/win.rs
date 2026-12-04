//! Just enough Win32 for a `no_std`, import-free mod: walk the PEB loader list to find
//! KernelBase/Kernel32, resolve exports by name and call LoadLibraryW.

use core::arch::asm;
use core::ffi::c_void;
use core::fmt;

type ExpandEnvironmentStringsW = unsafe extern "system" fn(*const u16, *mut u16, u32) -> u32;
type LoadLibraryW = unsafe extern "system" fn(*const u16) -> *mut c_void;
type GetLastError = unsafe extern "system" fn() -> u32;

pub enum Error {
    NoKernel,
    MissingExport(&'static str),
    PathTooLong,
    LoadFailed(u32),
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::NoKernel => f.write_str("kernelbase.dll / kernel32.dll not found in the PEB loader list"),
            Error::MissingExport(name) => write!(f, "export {} not found", name),
            Error::PathTooLong => f.write_str("expanded path is too long"),
            Error::LoadFailed(2) | Error::LoadFailed(3) => {
                f.write_str("file not found - run install-viper.bat (the DLL goes to %LOCALAPPDATA%\\squirtlesviper\\bin, not mods)")
            }
            Error::LoadFailed(code) => write!(f, "LoadLibraryW failed, Win32 error {}", code),
        }
    }
}

/// Process environment block of the current process (x64: gs:[0x60]).
unsafe fn peb() -> *const u8 {
    let value: *const u8;
    asm!("mov {}, gs:[0x60]", out(reg) value, options(nostack, readonly, preserves_flags));
    value
}

unsafe fn read<T: Copy>(address: *const u8, offset: usize) -> T {
    core::ptr::read_unaligned(address.add(offset) as *const T)
}

fn ascii_lower(c: u16) -> u16 {
    if (b'A' as u16..=b'Z' as u16).contains(&c) { c + 32 } else { c }
}

/// Base address of a loaded module, by file name (case-insensitive, ASCII).
unsafe fn find_module(name: &str) -> Option<*const u8> {
    let ldr: *const u8 = read(peb(), 0x18); // PEB.Ldr
    if ldr.is_null() {
        return None;
    }
    let head = ldr.add(0x20); // PEB_LDR_DATA.InMemoryOrderModuleList
    let mut link: *const u8 = read(head, 0);
    let mut guard = 0;
    while link != head && !link.is_null() && guard < 4096 {
        guard += 1;
        // `link` is LDR_DATA_TABLE_ENTRY.InMemoryOrderLinks (entry + 0x10).
        let base: *const u8 = read(link, 0x20); // DllBase (entry + 0x30)
        let length: u16 = read(link, 0x48); // BaseDllName.Length (entry + 0x58)
        let buffer: *const u16 = read(link, 0x50); // BaseDllName.Buffer (entry + 0x60)
        let chars = (length / 2) as usize;
        if !buffer.is_null() && chars == name.len() {
            let mut same = true;
            for (i, byte) in name.bytes().enumerate() {
                if ascii_lower(*buffer.add(i)) != ascii_lower(byte as u16) {
                    same = false;
                    break;
                }
            }
            if same {
                return Some(base);
            }
        }
        link = read(link, 0);
    }
    None
}

/// Address of a named export; forwarded exports are skipped (the caller tries another module).
unsafe fn find_export(base: *const u8, name: &str) -> Option<*const c_void> {
    let nt = base.add(read::<u32>(base, 0x3C) as usize);
    let directory_rva: u32 = read(nt, 0x88); // OptionalHeader64.DataDirectory[EXPORT].VirtualAddress
    let directory_size: u32 = read(nt, 0x8C);
    if directory_rva == 0 {
        return None;
    }
    let directory = base.add(directory_rva as usize);
    let count: u32 = read(directory, 0x18);
    let functions = base.add(read::<u32>(directory, 0x1C) as usize);
    let names = base.add(read::<u32>(directory, 0x20) as usize);
    let ordinals = base.add(read::<u32>(directory, 0x24) as usize);
    for i in 0..count as usize {
        let name_ptr = base.add(read::<u32>(names, i * 4) as usize);
        let mut matches = true;
        for (j, byte) in name.bytes().enumerate() {
            if *name_ptr.add(j) != byte {
                matches = false;
                break;
            }
        }
        if !matches || *name_ptr.add(name.len()) != 0 {
            continue;
        }
        let ordinal: u16 = read(ordinals, i * 2);
        let rva: u32 = read(functions, ordinal as usize * 4);
        if rva >= directory_rva && rva < directory_rva + directory_size {
            return None; // forwarder string, not code
        }
        return Some(base.add(rva as usize) as *const c_void);
    }
    None
}

unsafe fn resolve(name: &'static str) -> Result<*const c_void, Error> {
    let mut any = false;
    for module in ["kernelbase.dll", "kernel32.dll"] {
        if let Some(base) = find_module(module) {
            any = true;
            if let Some(address) = find_export(base, name) {
                return Ok(address);
            }
        }
    }
    Err(if any { Error::MissingExport(name) } else { Error::NoKernel })
}

/// Expands environment variables in `path` and calls LoadLibraryW. Returns the module base.
pub unsafe fn load_library_expanded(path: &str) -> Result<usize, Error> {
    let expand: ExpandEnvironmentStringsW = core::mem::transmute(resolve("ExpandEnvironmentStringsW")?);
    let load: LoadLibraryW = core::mem::transmute(resolve("LoadLibraryW")?);
    let last_error: GetLastError = core::mem::transmute(resolve("GetLastError")?);

    let mut source = [0u16; 260];
    if path.len() >= source.len() {
        return Err(Error::PathTooLong);
    }
    for (i, unit) in path.encode_utf16().enumerate() {
        source[i] = unit;
    }
    let mut expanded = [0u16; 1024];
    let written = expand(source.as_ptr(), expanded.as_mut_ptr(), expanded.len() as u32);
    if written == 0 || written as usize > expanded.len() {
        return Err(Error::PathTooLong);
    }
    let module = load(expanded.as_ptr());
    if module.is_null() {
        return Err(Error::LoadFailed(last_error()));
    }
    Ok(module as usize)
}
