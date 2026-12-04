//! Squirtles VIper bootstrap.
//!
//! VIper links every DLL in `mods\` into its patched copy of the game, and those mods are
//! `no_std` with no Windows imports, so the full trainer (D3D11 menu, MinHook, Lua, journal)
//! cannot be a VIper mod itself. This small mod is: when the player is first in the game
//! (or when F7 is pressed) it finds `LoadLibraryW` through the process environment block and
//! loads `%LOCALAPPDATA%\squirtlesviper\bin\squirtlesviper.dll`. That DLL then runs in its
//! standalone mode, opens its menu with Insert and writes its journal and mod data as usual.
//!
//! Keep squirtlesviper.dll OUT of the mods folder: VIper would try to link it.

#![no_std]

mod win;

use core::sync::atomic::{AtomicBool, Ordering};
use viper::{Key, Mod};

viper::register!(register);

/// Set once LoadLibraryW succeeded; LoadLibraryW is reference counted anyway.
static LOADED: AtomicBool = AtomicBool::new(false);

const DLL_PATH: &str = "%LOCALAPPDATA%\\squirtlesviper\\bin\\squirtlesviper.dll";

fn register(m: &mut Mod) {
    m.on_start(|_g| {
        load("on_start");
        Ok(())
    });
    // Manual fallback, and a way to retry after copying the DLL while the game runs.
    m.action("squirtles_load_trainer", Key::F7, |_g| {
        load("hotkey F7");
        Ok(())
    });
}

fn load(reason: &str) {
    if LOADED.load(Ordering::Acquire) {
        viper::log!("squirtles: trainer already loaded ({})", reason);
        return;
    }
    match unsafe { win::load_library_expanded(DLL_PATH) } {
        Ok(module) => {
            LOADED.store(true, Ordering::Release);
            viper::log!("squirtles: loaded {} at {:#x} ({}). Press Insert for the menu.", DLL_PATH, module, reason);
        }
        Err(error) => {
            viper::log!("squirtles: could not load {} ({}): {}", DLL_PATH, reason, error);
        }
    }
}
