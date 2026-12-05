# Building Miku and MikuTX 1.5.2

Use Python 3.11 on Windows, the [Hundekraft 3.3.1 SDK](https://raw.githubusercontent.com/Hundekraft/op1-workshop/1b655eb67350d55e51e36eeea31e6cdfc8a00c26/source/hundekraft-3.3.1-source.tar.gz) and the [Sysprogs bfin-elf GCC 4.6.3 toolchain](https://gnutoolchains.com/download/) with binutils 2.22.

Verify the SDK archive against its [SHA-256 checksum](https://raw.githubusercontent.com/Hundekraft/op1-workshop/1b655eb67350d55e51e36eeea31e6cdfc8a00c26/source/hundekraft-3.3.1-source.tar.gz.sha256), then extract it. From this repository's root, set the two paths to your extracted SDK and installed compiler and build both plugins in PowerShell.

```powershell
$env:KENNEL_DIR = 'C:\sdk\hundekraft-3.3.1-source\ext\kennel'
$env:BFIN_BIN = 'C:\toolchains\bfin-elf\bin'
python -X utf8 source/build_plugin.py
python -X utf8 source/build_plugin.py --tx
Get-FileHash plugins/*.knl -Algorithm SHA256
```

| Output | SHA-256 for v1.5.2 |
| --- | --- |
| miku.knl | bb20a219870e7ccf9984103d2a660fb611129144b3569e6de96756aeaf941557 |
| mikutx.knl | 2bd42470d2b4c96defe37770bc05e5972f332a0e0e7b75caab9a8f2b52906d30 |