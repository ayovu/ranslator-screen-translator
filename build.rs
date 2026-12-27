fn main() {
    println!("cargo:rerun-if-changed=native");
    println!("cargo:rerun-if-changed=translations");
    println!("cargo:rerun-if-env-changed=LRELEASE");
    println!("cargo:rerun-if-changed=assets/fonts");
    println!("cargo:rerun-if-changed=assets/icons");
    println!("cargo:rerun-if-changed=assets/io.github.ranslator.Ranslator.svg");
    println!("cargo:rustc-check-cfg=cfg(core_only)");
    println!("cargo:rerun-if-env-changed=RANSLATOR_CORE_ONLY");
    if std::env::var_os("RANSLATOR_CORE_ONLY").is_some() {
        println!("cargo:rustc-cfg=core_only");
        return;
    }
    println!("cargo:rerun-if-env-changed=RANSLATOR_REQUIRE_LINUX_INTEGRATIONS");
    let mut native = cmake::Config::new("native");
    native.profile("Release");
    let release_bundle = std::env::var_os("RANSLATOR_REQUIRE_LINUX_INTEGRATIONS").is_some();
    if release_bundle {
        native.define("RANSLATOR_REQUIRE_LINUX_INTEGRATIONS", "ON");
    }
    // Search area results in a Ranslator panel with Qt WebEngine when CMake finds it.
    // RANSLATOR_WEBENGINE=0 turns it off for a smaller build without Chromium. The value is
    // always passed, so a changed variable reconfigures a cached build.
    println!("cargo:rerun-if-env-changed=RANSLATOR_WEBENGINE");
    let webengine = match std::env::var("RANSLATOR_WEBENGINE") {
        Ok(value) => !matches!(
            value.trim().to_ascii_lowercase().as_str(),
            "0" | "off" | "no" | "false"
        ),
        Err(_) => true,
    };
    native.define("RANSLATOR_WEBENGINE", if webengine { "ON" } else { "OFF" });
    // Standard builds keep Saved Words strictly local; Ultimate builds add cloud vocabulary sync.
    println!("cargo:rustc-check-cfg=cfg(ranslator_ultimate)");
    println!("cargo:rerun-if-env-changed=RANSLATOR_ULTIMATE");
    let ultimate = match std::env::var("RANSLATOR_ULTIMATE") {
        Ok(value) => !matches!(
            value.trim().to_ascii_lowercase().as_str(),
            "0" | "off" | "no" | "false"
        ),
        Err(_) => true,
    };
    if ultimate {
        println!("cargo:rustc-cfg=ranslator_ultimate");
    }
    native.define("RANSLATOR_ULTIMATE", if ultimate { "ON" } else { "OFF" });
    let dst = native.build();
    println!("cargo:rustc-link-search=native={}/lib", dst.display());
    println!("cargo:rustc-link-lib=static=ranslator_ui");
    // CMake resolves the platform-specific Qt/KDE libraries and writes their absolute paths.
    let links = std::fs::read_to_string(dst.join("lib/link-libraries.txt")).unwrap();
    let macos = std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos");
    let mut framework_directories = std::collections::BTreeSet::new();
    for path in links.lines().filter(|line| !line.is_empty()) {
        println!("cargo:rustc-link-arg={path}");
        if let Some(directory) = path
            .split_once(".framework/")
            .filter(|_| macos)
            .and_then(|(prefix, _)| std::path::Path::new(prefix).parent())
        {
            framework_directories.insert(directory.to_path_buf());
        }
    }
    // cargo run/test must find Homebrew/SDK Qt before macdeployqt relocates it into an .app.
    for directory in framework_directories {
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", directory.display());
    }
    if macos {
        println!("cargo:rustc-link-lib=c++");
    } else {
        println!("cargo:rustc-link-lib=stdc++");
    }
}
