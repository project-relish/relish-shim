# relish-shim

Boot shim and boot-image tools for [Project Relish](https://github.com/project-relish/relish).

- `shim/`: the boot shim that runs from the Android boot image and starts XNU.
- `tools/mkadt.py`, `adt*.py`: the Apple device tree for each phone.
- `tools/mkpayload.py`, `mkguacboot.py`: the XNU payload and the Android boot v2 wrapper around it.
- `tools/kext-prelink.py`: prelinks kexts from your own KDK into the kernel.
- `tools/pac/lower-macho.py`: arm64e → arm64 lowering.
