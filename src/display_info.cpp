#include "cli.h"
#include "version.h"
#include "text_utils.h"

void displayInfo() {
	writeStdout("\nPNG Data Vehicle ZIP/JAR Edition (PDVZIP v");
	writeStdout(PDVZIP_VERSION);
	writeStdout(").\n"
		R"(Created by Nicholas Cleasby (@CleasbyCode) 6/08/2022.

Combine a PNG cover with a ZIP or JAR archive. The CLI writes a new file
in the current directory and reports its name and size in bytes.

Security warning:

pdvzip images can contain executable software. Running a polyglot grants its
embedded program access to your account and files with your current permissions.
Only run files you created from trusted inputs or verified with a trusted source.
Extract and inspect unfamiliar archives without launching their contents.
Listing entries does not verify the separate launcher or authenticate the file.

Inspect without running
  From a Linux terminal: unzip -l pzip_55183.png
  With the JDK:          jar tf pjar_19662.png
  On Windows, open a copy with a .zip extension in an archive viewer.

Cover image
  Use a .png file up to 4 MiB. Each dimension must be 68 to 4,096 pixels.
  Indexed PNG accepts 1, 2, 4 or 8 bits per pixel. RGB and RGBA require
  8 bits per channel. Native greyscale and 16-bit channels are unsupported.
  RGB/RGBA with up to 256 distinct colours converts to indexed colour.
  Images that remain truecolour must be at most 900 x 900 pixels.
  Processing may remove metadata, change the palette or shrink the image.
  APNG covers retain only the default image. Apply EXIF orientation to
  the pixels first if needed. The CLI warns when either change applies.
  Keep the original cover. A previous output cannot serve as a new cover.

Archive
  Use a non-empty .zip or .jar up to 2 GiB minus one byte, with at most
  2 GiB of uncompressed data in total. Use Stored or DEFLATE entries
  requiring ZIP 2.0 or earlier. Archive comments may be up to 16,345 bytes.
  Stored entries need final CRC and sizes in their local headers. Use
  DEFLATE when writing to a stream that cannot seek back to update them.
  The PNG trailer adds 16 binary bytes to the archive comment. Java and
  other text readers may report a changed or missing comment.
  Encryption, ZIP64, multi-disk archives, links and special files are rejected.
  Use ASCII names or UTF-8 names with the ZIP UTF-8 flag. Avoid absolute
  paths, parent traversal, Windows device names and case-insensitive conflicts.

  ZIP: The first local entry selects the launcher. Its full path must be
  ASCII and at least four characters long. An extensionless first file is
  treated as a Linux executable. A directory entry opens the folder.
  JAR: Include META-INF/MANIFEST.MF. Running with java -jar also requires
  a valid Main-Class entry and a compatible Java runtime.

  Optional arguments are visible in the output. Never include secrets.
  Each prompt accepts up to 1,024 bytes. Windows arguments must be ASCII.
  The entire iCCP data field, including both sets of arguments, must fit
  within 2,500 bytes.

Opening a trusted file
  Linux: The launcher supports sh (including dash) and Bash. Direct execution
  requires execute permission. Invoking the interpreter only requires read
  access to the image. ZIP extraction needs Info-ZIP unzip with -V support.
  Windows: The ZIP launcher uses tar.exe. See the README for .cmd handling.
  Run Windows .cmd polyglots from a clean directory, not a shared Downloads
  folder, because cmd.exe reads the PNG header line before the launcher runs.
  ZIP launchers create a new folder in the current working directory and
  normally move the image into it. An existing folder stops extraction.
  JAR: Running java -jar directly ignores the launcher's embedded arguments.

Sharing
  Output bytes = processed PNG bytes + archive bytes + iCCP data bytes + 24.
  Allow up to 2,524 bytes beyond the processed PNG and archive sizes.
  Check the actual output size against the host's current upload limit.
  Image editors and hosting services may discard the archive or launcher.
  Some PNG readers reject the unconventional use of iCCP and IDAT.
)");
}
