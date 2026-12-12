# Building Miku 1.6.1 and MikuTX 1.6.0

Use Python 3.11 on Windows, the [Hundekraft 3.3.1 SDK](https://raw.githubusercontent.com/Hundekraft/op1-workshop/1b655eb67350d55e51e36eeea31e6cdfc8a00c26/source/hundekraft-3.3.1-source.tar.gz) and the [Sysprogs bfin-elf GCC 4.6.3 toolchain](https://gnutoolchains.com/download/) with binutils 2.22.

Verify the SDK archive against its [SHA-256 checksum](https://raw.githubusercontent.com/Hundekraft/op1-workshop/1b655eb67350d55e51e36eeea31e6cdfc8a00c26/source/hundekraft-3.3.1-source.tar.gz.sha256), then extract it. From this repository's root, set the two paths to your extracted SDK and installed compiler and build both plugins in PowerShell.

```powershell
$env:KENNEL_DIR = 'C:\sdk\hundekraft-3.3.1-source\ext\kennel'
$env:BFIN_BIN = 'C:\toolchains\bfin-elf\bin'
python -X utf8 source/build_plugin.py
python -X utf8 source/build_plugin.py --tx
Get-FileHash plugins/*.knl -Algorithm SHA256
```

| Output | Version | SHA-256 |
| --- | --- | --- |
| miku.knl | 1.6.1 | 978f31d0c61fa8d494ebbedc30be3e6db76c420cb61895682a06b7172737ed47 |
| mikutx.knl | 1.6.0 | 6e251483148d9def44e90d13617c8e1f7b2a8154e6539579c759c2931ae963b8 |
