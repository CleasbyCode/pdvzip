# pdvzip

This is the C++ command-line edition. An [experimental Rust port](https://github.com/CleasbyCode/pdvzip-rs) is also available.

Combine a PNG cover with a ZIP or JAR archive in one file. An image viewer can display the cover, an archive reader can list the contents, and an embedded launcher can open the first ZIP entry or run a Java application.

> [!WARNING]
> **Treat a polyglot as executable software.** Running one gives its code access to your account and files with your current permissions. Only run files you created from trusted inputs or whose origin and integrity you have verified.
>
> [Inspect the archive](#inspect-without-running) before opening any files. Listing entries does not check the separate launcher or establish that the file is safe.

[Build](#build-on-linux) · [Create a file](#create-a-polyglot) · [Check input limits](#input-requirements) · [Troubleshoot](#troubleshooting)

The [web edition](https://cleasbycode.co.uk/pdvzip/app/) is also available. Check the upload form for its current limits. The CLI limits below apply to local files.

Inspired by [David Buchanan](https://www.da.vidbuchanan.co.uk/) and his Python project [tweetable-polyglot-png](https://github.com/DavidBuchanan314/tweetable-polyglot-png), this project uses a different [file layout](#how-the-file-works) and extraction method.

![Pop Art Dragon, an example PNG cover](https://raw.githubusercontent.com/CleasbyCode/pdvzip/main/demo_image/text_sine_powershell_zip.png)

Cover art *Pop Art Dragon* by [Glass Kite](https://bsky.app/profile/glasskite.bsky.social). PowerShell script `text-sine.ps1` by [Darren Shaw](https://x.com/gierrofo).

## Build on Linux

Use a C++23 compiler (GCC 14 or newer, or Clang 18 or newer with libstdc++ 14 or newer), CMake 3.20 or newer, Bash, `flock`, the zlib and libdeflate development files and either Ninja or Make.

On Debian or Ubuntu with a recent default compiler, run the following commands.

```sh
sudo apt update
sudo apt install git g++ cmake ninja-build util-linux zlib1g-dev libdeflate-dev

g++ --version   # confirm the reported version is 14 or newer

git clone https://github.com/CleasbyCode/pdvzip.git
cd pdvzip/src

bash ./compile_pdvzip.sh
sudo cp pdvzip /usr/bin
```
If g++ --version reports a version older than 14, install g++-14 where available and use CXX=g++-14 bash ./compile_pdvzip.sh for the last step. Run `pdvzip --info` to check the build.  

## Platform compatibility

These services have previously been used with polyglots. Their published upload limits are separate from the CLI limits and do not guarantee that a download will preserve the archive or launcher.

| Service | Published upload limit per image |
| --- | ---: |
| [X-Twitter](https://help.x.com/en/using-x/posting-gifs-and-pictures) | 5MiB |
| [Flickr](https://www.flickrhelp.com/hc/en-us/articles/4404079649300-Flickr-upload-requirements) | 200MiB |
| [ImgBB](https://imgbb.com/) | 32MiB |
| [Postimages](https://postimages.org/faq) (free or anonymous) | 32MiB |
| [ImgPile](https://imgpile.com/faq) | 97MiB |
| [*Bluesky]() | 2,000,000 Bytes (~1.9MiB) |

Hosts may resize, re-encode or strip metadata, even below these limits. Expanding an image on X before saving it may give a larger version, but it does not guarantee the original bytes. Keep a local copy and compare any downloaded copy with the original before relying on it.

> [!IMPORTANT]
> For ****Bluesky*** recovery, download the **original uploaded image** using the link supplied by `src/bsky/create_bsky_post.py`. The script uploads the image byte for byte, preserving its embedded data on the account's Personal Data Server (PDS).
>
> Saving the image displayed by Bluesky downloads a processed CDN copy.
>
> Use `--original-link-in-post` to include a clickable original-image download link in the post body, or `--original-link-in-alt` to include it in the image's alt text. 

Use [create_bsky_post.py](src/bsky/create_bsky_post.py) to upload the original bytes. Other clients may process the file before upload. The helper links to the [original blob](https://atproto.com/specs/blob) on the account’s Personal Data Server (PDS). 

Install Python 3.11+ with pip and venv (on Debian-based systems, `sudo apt install python3 python3-pip python3-venv curl`). The optional receipt command uses curl and Python 3 to verify the original. You need to create a Bluesky [app password](https://bsky.app/settings/app-passwords) to use with the python script. When prompted for the PNG path, enter the filename displayed by pdvzip's output image filename.

```sh
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r src/bsky/requirements.txt
read -rp 'PNG path: ' image

export ATP_AUTH_HANDLE='your-handle.bsky.social'
read -rsp 'Bluesky app password: ' ATP_AUTH_PASSWORD && printf '\n' && export ATP_AUTH_PASSWORD

python3 src/bsky/create_bsky_post.py "Your post body text here..." \
    --image "$image" \
    --alt-text "Description of the image here..." \
    --original-link-in-post

unset ATP_AUTH_PASSWORD
```

With `--original-link-in-post`, the script preserves any non-empty post text, adds a blank line when text is present, and appends:

```text
Use the following link to download this PNG image: <original-image URL>
```

The format label is `PNG`, `JPG`, `Webp`, or `GIF`, detected from the validated image contents rather than its filename. For a `pdvzip` output image, this is `PNG`.

The URL is marked as a **clickable link** in the published post, so viewers can open it directly. The script obtains the image CID during upload and constructs the link before creating the post; the original becomes publicly downloadable when the post references it.

The complete post, including the link, must fit the **300-grapheme and 3,000-byte limits**. The helper restricts `--original-link-in-post` to one image and rejects multiple images before login or upload. It checks both limits locally before login and again with the actual link after upload. Shorten the text or use the alt-text option if necessary.

To place the link in the image's alt text, replace `--original-link-in-post` with **`--original-link-in-alt`**. This preserves your description and appends a blank line, `Original image with embedded data:`, and the URL. Viewers can copy the URL from the alt text; whether it is clickable depends on their client. The combined description and link must fit the script's **2,000-character alt-text limit**, otherwise it stops before publishing and asks you to shorten the description.

Both options require `--image`, can be used together on a single-image post, and work with images accompanying a quoted post. For multiple images (up to four), use `--original-link-in-alt` instead: repeat `--image` and supply one `--alt-text` per image if using alt text. Each image receives its own original download link in attachment order. Without either link option, the script still prints the download links and any available curl commands in the terminal, but does not add them to the post or alt text.

The helper sends `Creating post:` to standard error. After a successful image post, standard output contains the post’s `uri` and `cid` as JSON, followed by download links and any available curl commands. If you capture standard output, parse the JSON separately from the instructions. Here is an example with `--original-link-in-post` and a placeholder URL.

```text
Important: Use the following URL to download the image from Bluesky (This link will also appear in the image post text on Bluesky):

<original-image URL>

Alternative download option using curl:

<complete curl and Python 3 verification pipeline from your receipt>

```

The helper offers this command only when it can verify a public HTTPS destination. Copy the complete pipeline from your own receipt. It pins a checked address, refuses redirects and verifies the image against its CID before writing a new file. The generated filename uses eight random digits and a validated extension (`.png`, `.jpg`, `.webp` or `.gif`). The helper never runs curl or includes its instructions in the post.

The printed post CID identifies the post record, **not the image**. Use the complete download link supplied by the script. It has this form:

```text
<PDS>/xrpc/com.atproto.sync.getBlob?did=<account-DID>&cid=<image-CID>
```

The helper checks the advertised PDS endpoint and falls back to the configured upload service. For extraction, run the verified download command from the receipt, then substitute the resulting filename below. A browser download from the plain link skips the command's address and digest checks.

```console
bash ./your_dowloaded_image_file
or
chmod +x ./your_download_image_file
./your_downloaded_image_file
```

No Bluesky login is required for the public download. If the browser saves the file under its CID **without an extension**, there is no need to rename it. If you want to save it with an extension, righ-click the image link in the post and select "Save as...", you can then give it a new name and correct extension.

Keep the post available: deleting it can make the original blob unavailable even if a processed CDN copy remains cached. Downloading the original preserves what was uploaded; it cannot restore metadata already removed before upload. Only use the provided link to download the image.

See the [helper README](src/bsky/README.md) for multiple images, replies, quote posts, link cards and validation details.

## Create a polyglot (ZIP/JAR)

Supply the cover first, followed by one archive. These examples use files in the current directory.

```text
$ pdvzip

Usage: pdvzip <cover_image> <zip/jar>
       pdvzip --info

pdvzip my_cover_image.png document_pdf.zip
pdvzip my_cover_image.png hello_world.jar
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

I originally built this separate demonstration for sharing on Twitter. I later updated the PowerShell script and replaced the embedded MP4 video. **This example was created independently of pdvzip.** It illustrates how different applications can interpret one file.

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

[LodePNG](https://github.com/lvandeve/lodepng) handles PNG encoding and decoding.

The bundled copy adds SSE2 optimisations on supported targets. The build disables LodePNG’s disk I/O, ancillary chunk handling, C++ wrappers and built-in CRC and zlib implementations.

License: [zlib](https://github.com/lvandeve/lodepng/blob/master/LICENSE)

Copyright © 2005–2026 Lode Vandevenne

[zlib](https://github.com/madler/zlib) decompresses PNG data, compresses indexed-colour PNG data through LodePNG and inflates raw DEFLATE streams during ZIP/JAR validation.

License: [zlib](https://github.com/madler/zlib/blob/develop/LICENSE)

Copyright © 1995–2026 Jean-loup Gailly and Mark Adler

[libdeflate](https://github.com/ebiggers/libdeflate) compresses truecolour PNG data through LodePNG, decompresses covers that will be re-encoded and computes CRC-32 checksums.

License: [MIT](https://github.com/ebiggers/libdeflate/blob/master/COPYING)

Copyright © 2016 Eric Biggers

[Hash Prospector lowbias32](https://github.com/skeeto/hash-prospector) provides Chris Wellons’ integer mixer for palette lookups.

License: [Unlicense / public domain dedication](https://github.com/skeeto/hash-prospector/blob/master/UNLICENSE)
