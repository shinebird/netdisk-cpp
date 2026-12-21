import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

import com.github.luben.zstd.ZstdOutputStream;
import org.apache.commons.compress.archivers.tar.TarArchiveEntry;
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream;
import org.apache.commons.compress.archivers.zip.Zip64Mode;
import org.apache.commons.compress.archivers.zip.ZipArchiveEntry;
import org.apache.commons.compress.archivers.zip.ZipArchiveOutputStream;
import org.apache.commons.compress.compressors.bzip2.BZip2CompressorOutputStream;
import org.apache.commons.compress.compressors.gzip.GzipCompressorOutputStream;
import org.apache.commons.compress.compressors.xz.XZCompressorOutputStream;

// Reproduce the streaming writers used by the original Java CompressUtil.
class LegacyDownloadArchive {
    public static void main(String[] args) throws Exception {
        Path root = Path.of(args[0]);
        byte[] content = Files.readAllBytes(root.resolve("input"));
        var names = List.of("folder/中文 +.bin", "long/" + "数据".repeat(20) + ".bin");
        try (var out = new ZipArchiveOutputStream(Files.newOutputStream(root.resolve("zip")))) {
            out.setUseZip64(Zip64Mode.Always);
            out.putArchiveEntry(new ZipArchiveEntry("empty/"));
            out.closeArchiveEntry();
            for (String name : names) {
                out.putArchiveEntry(new ZipArchiveEntry(name));
                out.write(content);
                out.closeArchiveEntry();
            }
        }
        for (String method : List.of("tar", "gzip", "bzip2", "xz", "zstd")) {
            try (OutputStream file = Files.newOutputStream(root.resolve(method));
                 OutputStream compressed = switch (method) {
                     case "gzip" -> new GzipCompressorOutputStream(file);
                     case "bzip2" -> new BZip2CompressorOutputStream(file);
                     case "xz" -> new XZCompressorOutputStream(file);
                     case "zstd" -> new ZstdOutputStream(file, 4);
                     default -> file;
                 };
                 var out = new TarArchiveOutputStream(compressed)) {
                out.setLongFileMode(TarArchiveOutputStream.LONGFILE_GNU);
                out.setBigNumberMode(TarArchiveOutputStream.BIGNUMBER_STAR);
                out.putArchiveEntry(new TarArchiveEntry("empty/"));
                out.closeArchiveEntry();
                for (String name : names) {
                    var entry = new TarArchiveEntry(name);
                    entry.setSize(content.length);
                    out.putArchiveEntry(entry);
                    out.write(content);
                    out.closeArchiveEntry();
                }
            }
        }
    }
}
