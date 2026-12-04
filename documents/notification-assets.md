<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

## Notification and Trophy Assets

shadPS4 renders notification and trophy popups with built-in fallbacks by default. To use custom textures and sounds extracted from system RCO archives, follow the steps below.

### Tools

The commands below use [rco-dump](https://github.com/angguss/rco-dump) and [vgmstream](https://github.com/vgmstream/vgmstream) (`vgmstream-cli`), though any equivalent RCO extractor and VAG audio converter can be used.

### 1. Extract RCO archives

Copy the following files from your console:

- `/system_ex/app/NPXS20001/psm/Application/resource/Sce.Vsh.ShellUI.Notification.rco`
- `/system_ex/app/NPXS20001/psm/Application/resource/Sce.Vsh.ShellUI.Trophy.rco`
- `/system_ex/vsh_asset/Sce.PlayStation.PUI.rco`

### 2. Dump RCO contents

```bash
rco-dump Sce.Vsh.ShellUI.Notification.rco
rco-dump Sce.Vsh.ShellUI.Trophy.rco
rco-dump Sce.PlayStation.PUI.rco
```

### 3. Convert notification sounds

```bash
for s in snd_msg_trophy snd_msg_system_msg snd_msg_notification snd_msg_ng_psbutton snd_msg_party_enter snd_msg_party_quit snd_ss_captured; do
  vgmstream-cli -o "Sce.PlayStation.PUI/sounds/${s}.wav" "Sce.PlayStation.PUI/sounds/${s}.vag"
done
```

### 4. Copy assets to `custom_trophy`

Copy the dumped textures and converted sounds into `<shadps4_dir>/custom_trophy/`. Both a flat layout and preserving `Sce.Vsh.ShellUI.Notification/textures/` and `Sce.Vsh.ShellUI.Trophy/textures/` are supported. `_4k` variants are loaded automatically when available.

```bash
cp Sce.Vsh.ShellUI.Notification/textures/tex_bg*.dds <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Notification/textures/tex_ps_button*.dds <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Notification/textures/tex_icon_*.dds <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Notification/textures/tex_default_*.dds <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Notification/textures/tex_device_*.dds <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Trophy/textures/tex_bronze*.png <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Trophy/textures/tex_silver*.png <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Trophy/textures/tex_gold*.png <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Trophy/textures/tex_platinum*.png <shadps4_dir>/custom_trophy/
cp Sce.Vsh.ShellUI.Trophy/textures/tex_default_trophy*.png <shadps4_dir>/custom_trophy/
cp Sce.PlayStation.PUI/sounds/*.wav <shadps4_dir>/custom_trophy/
```
