<p align="center">
  <img src="RGDS%20Flipnote.png" alt="RGDS Flipnote Logo" width="220">
</p>

# RGDS Flipnote

A lightweight, native C++/SDL2 **flipbook paint & frame-by-frame animation app** built for the **Anbernic RG DS Plus** running **BananaOS** (dual 640×480 screens, bottom touch canvas + top live theatre preview).

---

## Features

- **Dual-Screen Ergonomics & Clean Icon Top Bar:**
  - **Bottom touch screen:** crisp `256×192` pixel canvas scaled 2× (`512×384`) surrounded by thumb/stylus-friendly tool rails and a clean 3-group pixel-icon top bar (`Paint | Anim | Paper | Onion/Grid` · `Clear | New | Load | Save | Export` · `Sound Studio ♪ | Online Gallery | Dark Mode`).
  - **Top screen:** clean live preview & animation playback theatre (no onion-skin clutter), timeline progress bar, and gallery preview when loading projects.
- **Two Seamless Modes:**
  - **Paint Mode:** single-frame drawing with optional `16 px` grid, horizontal/vertical flip (`Flip H` / `Flip V`), and one-tap **Animate →** button to turn your drawing into Frame 1 of an animation.
  - **Anim Mode:** up to **99 frames**, **Onion Skin** (faint ghost of the previous frame), `+ Frame` / `Dup` / `Del`, `< / >` stepping, live `Play / Stop`, and **`1 / 2 / 4 / 6 / 8 / 12 / 15 FPS`** with direct `- / fps / +` controls.
- **Expandable Color Palette & Dithering:**
  - Toggleable **White** (warm notebook paper) or **Black** background (primary ink swaps automatically between black and white).
  - **4 always-visible Recently Used colors** on the right rail (starting with the 4 classic Flipnote inks: Black/White, Red, Blue, Green) + an **expandable Color Picker menu** right beside them featuring a live **HSV Color Wheel**, **Brightness slider**, 4 default quick-picks, and **8 user-customizable slots** (saved in `gallery.conf`, full custom colors embedded in `.flp` v2, PNG, and GIF exports).
  - **4 brush sizes** (`1 / 3 / 7 / 13 px`) and **4 live dithering patterns:** Solid, 50% Checkerboard, 25% Dots, and Diagonal Stripes — all working with **Pen, Line, Rect, and Flood Fill**!
  - **24-step Undo / Redo** stack.
- **Sound Studio (`1 × BGM` + `8 × SE1–SE8` — New in v1.3!):**
  - Tap the **♪ note icon** in the top bar to add audio directly to your Flipnotes:
    - **1 BGM track** (background music, up to **60 s**) + **8 color-coded Sound Effect slots (`SE1`–`SE8`**, up to **3 s** each) pinned per frame or tapped live during playback, visualized on an 8-lane mini timeline.
    - **3 Audio Sources:**
      1. **Built-in Microphone (`Rec Mic`)** with live VU meter, automatic DC-offset removal, and auto-gain normalization.
      2. **Local `.wav` Import (`Load WAV`)** from `/data/store/apps/rgds-flipnote/sounds/` (auto-resampled to 8 kHz mono).
      3. **Freesound CC0 Browser (`Freesound`)** right on the console — search free CC0 sounds via the touch keyboard, press **`A`** (or tap **`Test (A)`**) to preview, and import in one tap without a PC!
    - **Embedded `.flp` v3 Audio:** compact 4-bit **IMA ADPCM** (`~4 KB/s`, backward-compatible with v1/v2) — plays both on your RG DS Plus and directly in the browser on `https://flipnote.apo.co.pl` via Web Audio API.
- **RGDS Flipnote Gallery (Online Sharing — `https://flipnote.apo.co.pl`):**
  - Tap the **Online** button in the top bar to connect automatically to `https://flipnote.apo.co.pl` and browse community Flipnotes (**New**, **Top ★**, **Mine**) with **live top-screen animation & audio playback**!
  - Press **`A`** (or double-tap) on any Flipnote to open the quick action menu: **Save `.flp`** (keeps your current canvas), **Remix** (backs up your current canvas, then loads the Flipnote straight into the editor), or **★ Star / Unstar** (max 1 star per Flipnote, toggleable).
  - Supports full **99-frame animations with audio** (up to 10 MB uploads), one-tap **Upload**, **Report**, **Dark Mode** toggle (moon/sun icon), and built-in **Touch On-Screen Keyboard**.
  - **How to change your nickname:** open **Online → Setup → Name**, type your nickname on the touch keyboard, and press **OK** (saved in `gallery.conf`).
  - Web gallery (`https://flipnote.apo.co.pl`) lets anyone watch animations with sound, download multi-frame animations as animated **GIF** (and single-frame drawings as **PNG**), or grab the raw `.flp`.
  - Uses stock BananaOS `/usr/bin/curl` (full HTTPS/TLS support, zero extra library dependencies).
- **Save, Safety Backups & Multi-Format Export (`Exp`):**
  - Confirmation prompts (`Cancel (B)` / `Yes (A)`) before destructive actions (**Clear**, **New**, **Delete** frame/project/online post) + automatic safety backup to `projects/backup_before_clear.flp` before clearing or replacing a non-empty canvas.
  - Compact RLE-compressed `.flp` project format saved to `/data/store/apps/rgds-flipnote/projects/` with built-in **Load** gallery + top-screen preview.
  - Dedicated **`Exp`** menu exporting straight to `/data/screenshots/` in 4 formats (all dependency-free):
    - **PNG Image (`512×384`)** — lossless 4-bit indexed PNG (~98 KB)
    - **Animated GIF (`512×384`)** — looping GIF89a animation at your chosen FPS (`1..15 FPS`)
    - **BMP Image (`512×384`)** — classic uncompressed bitmap
    - **Sprite Sheet PNG** — all frames tiled in one PNG grid (`256×192` per frame)
  - Automatic draft save (`autosave.flp`) on exit so you never lose work.

---

## Installation (Stock BananaOS — No SSH Needed)

1. Download **`rgds-flipnote.zip`** from the [Releases](https://github.com/Gerberrrrr/rgds-flipnote/releases) page.
2. Extract the archive directly into the root of your BananaOS SD card (`BANANA` partition — via PC card reader, Wi-Fi SMB `\\<console-ip>\banana`, or on-device **Files** app → `X` → `Unpack...`).
   The `store/` folder will merge cleanly with the existing `store/` folder on the card:
   - `store/apps/rgds-flipnote/rgds-flipnote`
   - `store/apps/rgds-flipnote/font.ttf`
   - `store/tiles/RGDS Flipnote.sh`
   - `store/tiles/media/box/RGDS Flipnote.png`
3. Refresh the **Apps** shelf on your RG DS Plus and launch **RGDS Flipnote**.

---

## Controls (Left-Hand Shortcuts While Drawing with Stylus)

| Button | Action |
|---|---|
| **Touch (Bottom Screen)** | Draw on canvas & tap toolbar / palette / timeline |
| **L1 / R1** | Undo / Redo |
| **Y** | Quick toggle **Pen ↔ Eraser** |
| **X** | Toggle **Onion Skin** (Anim) or **16 px Grid** (Paint) |
| **A** | Play / Pause animation (Anim), Open/Action menu (Gallery/Online), or **Preview sound** (Freesound / WAV) |
| **B** | Back / Cancel / Stop preview |
| **D-Pad (while Playing)** | Change playback speed (`1` – `15 FPS`) live |
| **D-Pad Left / Right** | Previous / Next frame (Anim) or cycle color (Paint) |
| **D-Pad Up / Down** | Increase / Decrease brush size (or scroll Gallery) |
| **SELECT** | Save `.flp` project + Quick export `.png` |
| **START** | Auto-save draft (`autosave.flp`) and exit |

---

## Building from Source (AArch64 Cross-Compile)

Requires `aarch64-linux-gnu-g++`, SDL2 headers (`/usr/include/SDL2`), and AArch64 `libSDL2.so` / `libSDL2_ttf.so` from BananaOS in `./sysroot/lib`:

```bash
make
```

Or manually:

```bash
aarch64-linux-gnu-g++ -O2 -Wall -Wextra main.cpp -o rgds-flipnote \
  -I/usr/include/SDL2 -L./sysroot/lib -lSDL2 -lSDL2_ttf -Wl,--allow-shlib-undefined
```

---

## License

- Source code: **MIT License** (see [LICENSE](LICENSE)).
- Bundled UI font in release archives (`font.ttf`): **Adwaita Mono Bold** (based on Iosevka), licensed under **SIL Open Font License 1.1** (see [FONT-LICENSE.txt](FONT-LICENSE.txt)).
