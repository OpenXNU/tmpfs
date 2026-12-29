# tmpfs

Clean-room in-memory file system (`tmpfs`) written in Rust (`#![no_std]`) with an XNU kernel extension (`kext/`).

## Build and test

### Host library and model tests

```sh
cargo test
```

### XNU kernel extension (`kext/`)

Requires:
- Rust nightly (`-Z build-std=core,alloc`)
- An `x86_64` Darwin `clang` (`CC`)
- A macOS SDK (`SDKROOT`)
- An XNU kernel headers install including `Kernel.framework/Headers` and `Kernel.framework/PrivateHeaders` (`KERNEL_HEADERS`)

```sh
CC=/path/to/x86_64-darwin-clang \
SDKROOT=/path/to/MacOSX.sdk \
KERNEL_HEADERS=/path/to/xnu-headers \
./kext/build.sh
```

Output bundle: `kext/target/tmpfs.kext`.

## License

MIT License (see `LICENSE`).
