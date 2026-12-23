package dev.nfs3ps1.port;

import java.io.BufferedInputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** A file the player has picked as the disc image: the image itself, or a ZIP with it. What the image is, is for GameImage.check. */
final class ImageSource implements AutoCloseable
{
    /** Endings of images that runtime/disc.cpp reads. The first ones are looked for first. */
    static final String[] KINDS = { "chd", "bin", "img", "mdf", "nrg", "pbp", "ecm", "iso" };

    enum Refusal { ARCHIVE, EMPTY_ZIP }

    static final class Refused extends IOException
    {
        final Refusal why;

        Refused(Refusal why)
        {
            super(why.name());
            this.why = why;
        }
    }

    final InputStream data;
    /** One of KINDS. */
    final String kind;
    private final Counted picked;

    private ImageSource(InputStream data, String kind, Counted picked)
    {
        this.data = data;
        this.kind = kind;
        this.picked = picked;
    }

    /** One of KINDS, or "". */
    static String kind(String name)
    {
        String ending = name.substring(name.lastIndexOf('.') + 1).toLowerCase(Locale.ROOT);
        for (String kind : KINDS)
            if (kind.equals(ending) && name.length() > kind.length() + 1)
                return kind;
        return "";
    }

    static ImageSource open(InputStream file, String name) throws IOException
    {
        Counted picked = new Counted(new BufferedInputStream(file, 1 << 16));
        byte[] head = new byte[4];
        picked.mark(head.length);
        int count = 0;
        for (int got; count < head.length && (got = picked.read(head, count, head.length - count)) > 0; )
            count += got;
        picked.reset();
        String start = new String(head, 0, count, java.nio.charset.StandardCharsets.ISO_8859_1);
        if (start.equals("Rar!") || start.equals("7z\u00BC\u00AF"))
            throw new Refused(Refusal.ARCHIVE);
        if (!start.equals("PK\3\4"))
        {
            String kind = kind(name);
            return new ImageSource(picked, kind.isEmpty() ? "bin" : kind, picked);
        }
        ZipInputStream zip = new ZipInputStream(picked);
        for (ZipEntry entry; (entry = zip.getNextEntry()) != null; )
        {
            String kind = kind(entry.getName().substring(entry.getName().lastIndexOf('/') + 1));
            if (!entry.isDirectory() && !kind.isEmpty())
                return new ImageSource(zip, kind, picked);
        }
        throw new Refused(Refusal.EMPTY_ZIP);
    }

    /** How much of the picked file is read by now. */
    long read() { return picked.count; }

    @Override
    public void close() throws IOException { data.close(); }

    private static final class Counted extends FilterInputStream
    {
        long count;
        private long marked;

        Counted(InputStream in) { super(in); }

        @Override public int read() throws IOException
        {
            int value = super.read();
            if (value >= 0)
                count++;
            return value;
        }

        @Override public int read(byte[] to, int offset, int length) throws IOException
        {
            int got = super.read(to, offset, length);
            if (got > 0)
                count += got;
            return got;
        }

        @Override public long skip(long n) throws IOException
        {
            long got = super.skip(n);
            count += got;
            return got;
        }

        @Override public void mark(int limit)
        {
            super.mark(limit);
            marked = count;
        }

        @Override public void reset() throws IOException
        {
            super.reset();
            count = marked;
        }
    }
}
