import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import org.apache.commons.compress.archivers.ArchiveInputStream;
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream;
import org.apache.commons.compress.archivers.zip.ZipArchiveInputStream;
import org.apache.commons.compress.compressors.bzip2.BZip2CompressorInputStream;
import org.apache.commons.compress.compressors.gzip.GzipCompressorInputStream;
import org.apache.commons.compress.compressors.xz.XZCompressorInputStream;
import org.apache.commons.compress.compressors.zstandard.ZstdCompressorInputStream;

class LegacyUploadArchive {
    public static void main(String[] args) throws Exception {
        Path expected = Path.of(args[2]);
        try (InputStream source = Files.newInputStream(Path.of(args[1]));
             ArchiveInputStream<?> archive = switch (args[0]) {
                 case "zip" -> new ZipArchiveInputStream(source);
                 case "tar" -> new TarArchiveInputStream(source);
                 case "xz" -> new TarArchiveInputStream(new XZCompressorInputStream(source));
                 case "gzip" -> new TarArchiveInputStream(new GzipCompressorInputStream(source));
                 case "bzip2" -> new TarArchiveInputStream(new BZip2CompressorInputStream(source));
                 case "zstd" -> new TarArchiveInputStream(new ZstdCompressorInputStream(source));
                 default -> throw new IllegalArgumentException(args[0]);
             }) {
            var entry = archive.getNextEntry();
            if (entry == null || !entry.getName().equals(expected.getFileName().toString()) ||
                    !Arrays.equals(archive.readAllBytes(), Files.readAllBytes(expected)) ||
                    archive.getNextEntry() != null)
                throw new AssertionError("Java receiver could not read " + args[0]);
        }
    }
}
