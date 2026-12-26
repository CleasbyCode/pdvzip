# pdvzip-rs

This is the experimental Rust port of [pdvzip](https://github.com/CleasbyCode/pdvzip), the C++ PNG and archive tool.

Combine a PNG cover with a ZIP or JAR archive in one file. An image viewer can display the cover, an archive reader can list the contents, and an embedded launcher can open the first ZIP entry or run a Java application.

> [!WARNING]
> **Treat a polyglot as executable software.** Running one gives its code access to your account and files with your current permissions. Only run files you created from trusted inputs or whose origin and integrity you have verified.
>
> [Inspect the archive](#inspect-without-running) before opening any files. Listing entries does not check the separate launcher or establish that the file is safe.

[Build](#build-on-linux) · [Create a file](#create-a-polyglot) · [Check input limits](#input-requirements) · [Troubleshoot](#troubleshooting)

The [web edition](https://cleasbycode.co.uk/pdvzip/app/) is also available. Check the upload form for its current limits. The CLI limits below apply to local files.

Inspired by [David Buchanan](https://www.da.vidbuchanan.co.uk/) and his Python project [tweetable-polyglot-png](https://github.com/DavidBuchanan314/tweetable-polyglot-png), this project uses a different [file layout](#how-the-file-works) and extraction method.

![Pop Art Dragon, an example PNG cover](https://raw.githubusercontent.com/CleasbyCode/pdvzip/main/demo_image/pzip_63797.png)

Cover art *Pop Art Dragon* by [Glass Kite](https://bsky.app/profile/glasskite.bsky.social). PowerShell script `text-sine.ps1` by [Darren Shaw](https://x.com/gierrofo).

## Build on Linux

Use Rust 1.85 or newer with Cargo and a system linker. This crate uses the Rust 2024 edition. Install the toolchain using [rustup](https://rustup.rs/) if needed.

On Debian or Ubuntu, install the build tools and build the locked release.

```sh
sudo apt update
sudo apt install build-essential git
git clone https://github.com/CleasbyCode/pdvzip-rs.git
cd pdvzip-rs
cargo build --release --locked
./target/release/pdvzip-rs --info
```

The examples below assume `pdvzip-rs` is on your PATH. Install it with `sudo install -m 755 target/release/pdvzip-rs /usr/local/bin/pdvzip-rs` or use `./target/release/pdvzip-rs` from the repository root.

## Create a polyglot

Supply the cover first, followed by one archive. These examples use files in the current directory.

```sh
pdvzip-rs my_cover_image.png document_pdf.zip
pdvzip-rs my_cover_image.png hello_world.jar
pdvzip-rs --info
```

The CLI writes a new file in the current directory and prints its size in bytes. For example, a ZIP might produce `pzip_55183.png` and a JAR might produce `pjar_19662.png`. The numeric suffix varies. Keep the original cover and archive.

### Choose the first ZIP entry

The launcher selects the entry with the **lowest local file header offset**, usually the first one added. An archive viewer may sort entries differently. If a directory entry comes first, the launcher opens that directory. For a regular file, the extension of its final path component determines the action. An extensionless first file is treated as a Linux executable.

The first ZIP entry must have an ASCII path of at least four characters. The length includes any directory prefix and, for a directory entry, its trailing slash. JARs use the manifest instead.

### Optional arguments

For Java applications, Python, JavaScript, PowerShell, shell scripts and executables, the CLI prompts for arguments on each applicable platform. Press Enter to leave a line empty. Quote values containing spaces, for example `--title "My document"`.

- Each input line can contain up to 1,024 bytes. Windows arguments must be ASCII and cannot contain literal double quotes after parsing.
- The generated launcher, quoted values and padding must all fit within the 2,500-byte `iCCP` data limit. A line below 1,024 bytes can still exceed that combined limit.
- ZIP programs run from the new extraction folder. Resolve relative paths from there. JAR launchers do not create that folder.
- **Never include passwords, tokens or other secrets.** Anyone with the image can read the embedded arguments.

## Input requirements

### PNG cover

Use a `.png` file of at most **4 MiB** (4,194,304 bytes). Both width and height must be at least 68 pixels and at most 4,096 pixels before processing.

| Input | Supported depth | Maximum width and height |
| --- | --- | --- |
| Indexed colour (type 3) | 1, 2, 4 or 8 bits per pixel | 4,096 × 4,096 |
| RGB or RGBA (types 2 and 6) with up to 256 distinct colours | 8 bits per channel | 4,096 × 4,096 after palette conversion |
| RGB or RGBA that remains truecolour | 8 bits per channel | 900 × 900 |

The CLI converts RGB and RGBA covers with at most 256 distinct colours to indexed colour. Alpha differences count towards that total. The 900-pixel limit applies **after** the conversion attempt and **before** any compatibility resize.

Native greyscale PNGs (types 0 and 4) and 16-bit channels are unsupported. An RGB image that looks grey is still an RGB image. The CLI may reduce dimensions, re-encode pixels and remove metadata, including embedded colour profiles. It also removes any data after the end of the PNG and prints how much it removed.

For animated PNGs, only the default image survives. It can differ from every animation frame. The CLI also removes EXIF orientation without rotating or mirroring the pixels. It warns about both changes. To preserve the intended appearance, export the desired frame as a static PNG and apply any orientation to the pixels before embedding.

### ZIP and JAR archives

| Limit | Maximum |
| --- | ---: |
| Archive file size | 2,147,483,647 bytes (2 GiB minus one byte) |
| Total uncompressed entry data | 2 GiB |
| Original archive comment | 16,345 bytes |
| Single path component | 255 bytes |
| Entry path excluding a directory's final slash | 3,840 bytes |
| Combined case-folded path data | 1 MiB |

- Use a non-empty, single-disk `.zip` or `.jar` with Stored or DEFLATE entries requiring ZIP version 2.0 or earlier. Encrypted archives, ZIP64, symbolic links and special files are rejected.
- For reader compatibility, Stored entries must include their final CRC and sizes in the local header, even with a data descriptor. Write to a seekable file or use DEFLATE if your ZIP writer leaves placeholders when streaming.
- Use relative paths with forward slashes. Avoid empty components, `.`, `..`, Windows device names such as `CON` or `NUL`, trailing spaces or dots, and names that conflict after case folding.
- Use ASCII names or valid UTF-8 names with the ZIP UTF-8 flag set. The [first ZIP entry](#choose-the-first-zip-entry) has stricter requirements. For entries with non-ASCII names, the output may change the "version made by" field so that Info-ZIP `unzip` keeps the name.
- The CLI checks archive structure, entry data and CRCs. Inconsistent headers and certain extra fields, including alternate filename metadata, can cause rejection even if an archive viewer opens the file.
- The output appends 16 binary bytes to the archive comment for the PNG trailer. Text readers such as Java’s `ZipFile.getComment()` may return a changed comment or `null`. Keep the original archive if you need its comment.
- A JAR must contain `META-INF/MANIFEST.MF`. To run it with `java -jar`, supply a compatible Java runtime and a valid `Main-Class` declaration. Successful embedding alone does not establish that the JAR is runnable.

For compatibility, avoid nesting other ZIPs or polyglots. The CLI validates the outer archive and does not recursively inspect the contents of nested archives.

## Inspect without running

Use an archive reader to list the entries. Replace these example names with your own.

```sh
unzip -l pzip_55183.png
jar tf pjar_19662.png
```

The `jar` tool comes with the JDK. You can also use `unzip -l` for a JAR. On Windows, open a **copy** with the extension `.zip` in an archive viewer. Renaming a copy changes its file association only.

To retrieve the files without invoking the launcher, extract the archive into a new, empty directory. Treat the polyglot as read-only. Editing the archive or resaving the image may damage the other parts of the file.

## Open a trusted file

> [!WARNING]
> The launcher can run code immediately after extraction. Use the following examples only with files you trust.

### ZIP on Linux

The launcher works with POSIX `sh` (including Dash) and Bash. To run a local file you created, invoke it with `sh`.

```sh
sh ./pzip_55183.png
```

You can also invoke `bash` explicitly. Both interpreters need read access to the file. Direct execution as `./pzip_55183.png` requires execute permission and a shell that handles the PNG header. The Linux CLI sets executable permissions on creation. Downloading or copying a file may lose those permissions.

### ZIP on Windows

For a trusted local file, rename the `.png` extension to `.cmd` and run it from Command Prompt. Windows may display a security warning. If you cannot verify the file, stop and inspect the archive instead.

### Where the ZIP files go

Both launchers create a folder in the **current working directory**. For example, `pzip_55183.png` normally creates `pzip_55183`. Extraction stops if that folder already exists. The launcher normally moves the image into the new folder. On Windows it also restores the `.png` extension. A name collision or failed extraction can leave the original file in place.

### Runtime dependencies

ZIP extraction requires Info-ZIP `unzip` with `-V` support on Linux and `tar.exe` on Windows. On Debian or Ubuntu, install `unzip` and, for desktop file handling, `xdg-utils`. The application or interpreter for the selected entry must also be available.

| First entry | Linux | Windows |
| --- | --- | --- |
| Supported audio or video | mpv, then VLC, then Firefox | Default application |
| PDF | Evince, then Firefox | Default application |
| Python | `python3` | `python3` |
| JavaScript | `node` | `node` |
| PowerShell | `pwsh` | `pwsh.exe`, then `powershell.exe` |
| Folder or unrecognised extension | `xdg-open` | Default shell association |
| Windows executable | Extract only | Run the program |
| Extensionless file | Run the program | Extract only |
| Shell script | Run the script using its interpreter | Requires a compatible handler |

### Java applications

For a trusted executable JAR, `java -jar pjar_19662.png` runs the Java application directly on Linux or Windows. Supply any arguments after the filename. Java does not read arguments stored in the PNG launcher.

To use embedded arguments, invoke the trusted image through `sh` or Bash on Linux, or use the `.cmd` method on Windows. The Windows JAR launcher normally renames the file back to `.png` afterwards.

### Demonstration videos

https://github.com/user-attachments/assets/c6d365e8-07ba-4925-ad00-97c81e8bb381

https://github.com/user-attachments/assets/77472a02-52dd-4a5c-a035-b30dcc842cce

https://github.com/user-attachments/assets/0390a249-6cd4-4b89-8db5-08ca9742c07b

https://github.com/user-attachments/assets/e55e9671-423c-4439-89e6-356c0080b4c1

https://github.com/user-attachments/assets/8d6d97c1-4c70-4f60-bba5-b01fad08b60e

https://github.com/user-attachments/assets/9451ad50-4c7c-4fa3-a1be-3854189bde00

## How the file works

The launcher occupies the PNG `iCCP` chunk. The archive occupies an additional, final `IDAT` chunk after the compressed image stream. The CLI adjusts ZIP offsets and the archive comment length so an archive reader can locate entries in the combined file.

This is an unconventional use of PNG. The [PNG specification](https://www.w3.org/TR/png-3/#11iCCP) defines `iCCP` for a compressed ICC colour profile. A strict reader may reject the launcher data. Decoders may ignore [unused bytes at the end of IDAT](https://www.w3.org/TR/png-3/#11IDAT), and image editors may discard them. A visible image alone does not prove the archive survived.

### Estimate the output size

```text
Output bytes = processed PNG bytes + archive bytes + iCCP data bytes + 24
```

The two additional chunks use 12 bytes of framing each. Allow up to **2,524 bytes** for framing and launcher data together. The processed PNG can differ in size from your original cover.

For example, with a hypothetical 5 MiB limit and a **processed** cover of 307,200 bytes, the conservative archive budget is **5,242,880 − 307,200 − 2,524 = 4,933,156 bytes**. Check the actual output size printed by the CLI.

## Platform compatibility

These services have previously been used with polyglots. Their published upload limits are separate from the CLI limits and do not guarantee that a download will preserve the archive or launcher.

| Service | Published upload limit per image |
| --- | ---: |
| [X](https://help.x.com/en/using-x/posting-gifs-and-pictures) | 5 MB |
| [Flickr](https://www.flickrhelp.com/hc/en-us/articles/4404079649300-Flickr-upload-requirements) | 200 MB |
| [ImgBB](https://imgbb.com/) | 32 MB |
| [Postimages](https://postimages.org/faq) (free or anonymous) | 32 MB |
| [ImgPile](https://imgpile.com/faq) | 97 MB |

Hosts may resize, re-encode or strip metadata, even below these limits. Expanding an image on X before saving it may give a larger version, but it does not guarantee the original bytes. Keep a local copy and compare any downloaded copy with the original before relying on it.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| `IDAT data continues after the end of its zlib stream` | The cover contains extra data after the compressed pixels. Use the original PNG instead of a previous polyglot. |
| Unsupported colour type or bit depth | Export the cover as 8-bit-per-channel RGB/RGBA or a supported indexed PNG. |
| Truecolour dimensions exceed the limit | Reduce both dimensions to at most 900 pixels each, or export an indexed image within its limits. |
| Archive rejected | Check the [archive limits](#zip-and-jar-archives), compression method, entry names and comment length. |
| Launcher too large | Shorten the first entry's path or the optional arguments. |
| Extraction stops | Check for an existing output folder and the required extractor. Inspect any partial files before retrying in a fresh directory. |
| Java reports a missing main manifest attribute | Check the JAR's `Main-Class` declaration. |

## An eight-format PNG polyglot

I originally built this separate demonstration for sharing on Twitter. I later updated the PowerShell script and replaced the embedded MP4 video. **This example was created independently of pdvzip-rs.** It illustrates how different applications can interpret one file.

> [!WARNING]
> This demonstration contains executable Java and PowerShell code. Watching the video does not require running either program. A filename extension does not verify the file's contents.

![Eight-format PNG polyglot demonstration](https://raw.githubusercontent.com/CleasbyCode/pdvzip/main/demo_image/Png_P0wershell_Z1p.png)

https://github.com/user-attachments/assets/d1b5888c-fe91-4a58-8ad6-731d9165a57c

The file has eight interpretations. The table describes the original demonstration. Results depend on the application, version and operating system.

| Format | What the demonstration shows |
| --- | --- |
| PNG | The cover image in an image viewer |
| HTML (`.htm`) | A web page in a browser |
| ZIP | Archive entries in Windows Explorer or Info-ZIP |
| MP3 | Audio playback in VLC |
| JAR | A Java application that opens the desktop calculator |
| RAR | A second archive readable with WinRAR or `unrar` |
| PDF | A document in a PDF viewer or compatible browser |
| PowerShell (`.ps1`) | A script that extracts and plays the embedded MP4 video |

Video credit goes to [@doopiidoop](https://x.com/doopiidoop).

## Third-Party Software and Assets

### Direct dependencies

- [png](https://github.com/image-rs/image-png) (`image-png`) — PNG decoding and encoding.

  License: [MIT](https://github.com/image-rs/image-png/blob/master/LICENSE-MIT) / [Apache-2.0](https://github.com/image-rs/image-png/blob/master/LICENSE-APACHE)

  Copyright © 2015 nwin; maintained by the image-rs Developers.

- [flate2](https://github.com/rust-lang/flate2-rs) — DEFLATE and zlib-stream decompression, and compression of re-encoded covers.

  License: [MIT](https://github.com/rust-lang/flate2-rs/blob/main/LICENSE-MIT) / [Apache-2.0](https://github.com/rust-lang/flate2-rs/blob/main/LICENSE-APACHE)

  Copyright © 2014–2026 Alex Crichton.

- [simd-adler32](https://github.com/mcountryman/simd-adler32) 0.3.8 — Adler-32 checksums for re-encoded covers.

  License: [MIT](https://github.com/mcountryman/simd-adler32/blob/main/LICENSE.md)

- [crc32fast](https://github.com/srijs/rust-crc32fast) — CRC-32 calculation for PNG chunks, ZIP entries and extraction scripts.

  License: [MIT](https://github.com/srijs/rust-crc32fast/blob/master/LICENSE-MIT) / [Apache-2.0](https://github.com/srijs/rust-crc32fast/blob/master/LICENSE-APACHE)

  Copyright © 2018 Sam Rijs, Alex Crichton, and contributors.

- [libc](https://github.com/rust-lang/libc) — Linux file-opening constants used for secure file handling.

  License: [MIT](https://github.com/rust-lang/libc/blob/main/LICENSE-MIT) / [Apache-2.0](https://github.com/rust-lang/libc/blob/main/LICENSE-APACHE)

  Copyright © The Rust Project Developers.

- [rustix](https://github.com/bytecodealliance/rustix) — Safe Linux system-call wrappers (O_TMPFILE, linkat and renameat2 with RENAME_NOREPLACE) used to publish output files atomically without replacing existing files. Linux builds only.

  License: [Apache-2.0 WITH LLVM-exception](https://github.com/bytecodealliance/rustix/blob/main/LICENSE-Apache-2.0_WITH_LLVM-exception) / [Apache-2.0](https://github.com/bytecodealliance/rustix/blob/main/LICENSE-APACHE) / [MIT](https://github.com/bytecodealliance/rustix/blob/main/LICENSE-MIT)

  Copyright © the rustix contributors (Dan Gohman, Jakub Konka, and others).

### Transitive production dependencies

- adler2 2.0.1 — 0BSD OR MIT OR Apache-2.0
- bitflags 1.3.2 — MIT OR Apache-2.0
- bitflags 2.13.0 — MIT OR Apache-2.0
- cfg-if 1.0.4 — MIT OR Apache-2.0
- fdeflate 0.3.7 — MIT OR Apache-2.0
- [linux-raw-sys](https://github.com/sunfishcode/linux-raw-sys) 0.12.1 — Apache-2.0 WITH LLVM-exception OR Apache-2.0 OR MIT
- [miniz_oxide](https://github.com/Frommi/miniz_oxide) 0.8.9 — MIT OR zlib OR Apache-2.0

`Cargo.lock` also lists `windows-sys` 0.61.2 and `windows-link` 0.2.1 (Windows-only dependencies of `rustix`, never compiled on Linux), as well as `errno` 0.3.14 (`rustix`'s `libc`-backend dependency, not compiled on standard Linux architectures such as `x86_64` and `aarch64` that use `rustix`'s default `linux-raw-sys` backend, and only used if building for a Linux target or configuration that falls back to `rustix`'s `libc` backend).

### Algorithms

- [Hash Prospector lowbias32](https://github.com/skeeto/hash-prospector) — The palette lookup implementation incorporates Chris Wellons’ `lowbias32` integer mixer.

  License: [Unlicense / public domain dedication](https://github.com/skeeto/hash-prospector/blob/master/UNLICENSE)

### Performance and cover checks

After building the release binary, run `python3 -B tests/cover_archive_tests.py target/release/pdvzip-rs`
for CLI metadata warnings and streamed archive diagnostics. Run
`python3 tests/benchmark.py target/release/pdvzip-rs` to measure median warm-cache
wall times. Add `--baseline /path/to/old-rust-binary` to alternate builds and
check output bytes against a previous Rust release. Benchmark fixtures are
temporary and the generated files are never launched.
