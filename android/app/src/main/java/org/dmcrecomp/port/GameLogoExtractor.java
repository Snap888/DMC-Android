package org.dmcrecomp.port;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;

/**
 * Reads the game logo at runtime from the user's own DMC-DevilMayCry.exe
 * (largest PNG-encoded RT_ICON in the PE32 resource directory) and caches
 * the user's extracted icon in app-private storage for instant subsequent display.
 *
 * Zero-asset BYOD: nothing from the retail game is bundled in the APK; the
 * .exe is only opened read-only on-device.
 */
public final class GameLogoExtractor {

    private static final int RT_ICON = 3;
    private static final int MAX_ICON_BYTES = 4 * 1024 * 1024;
    private static final String CACHE_FILENAME = "cached_game_logo.png";

    private GameLogoExtractor() {}

    /** @return previously cached user-extracted logo from app-private filesDir, or null. */
    public static Bitmap loadCached(Context context) {
        if (context == null) return null;
        try {
            File cached = new File(context.getFilesDir(), CACHE_FILENAME);
            if (!cached.isFile() || cached.length() < 24 || cached.length() > MAX_ICON_BYTES) {
                return null;
            }
            return BitmapFactory.decodeFile(cached.getAbsolutePath());
        } catch (RuntimeException | OutOfMemoryError e) {
            return null;
        }
    }

    /**
     * Extracts the largest PNG RT_ICON from the user's DMC-DevilMayCry.exe,
     * caches the PNG bytes privately on-device for instant next-launch display,
     * and returns the decoded Bitmap (or null if unavailable).
     */
    public static Bitmap loadAndCacheFromGameDir(Context context, String gameDir) {
        byte[] png = readPngBytesFromGameDir(gameDir);
        if (png == null) return null;
        Bitmap bmp;
        try {
            bmp = BitmapFactory.decodeByteArray(png, 0, png.length);
        } catch (RuntimeException | OutOfMemoryError e) {
            return null;
        }
        if (bmp != null && context != null) {
            saveCachedPng(context, png);
        }
        return bmp;
    }

    /** @return the decoded logo, or null if the exe or a PNG icon cannot be found. */
    public static Bitmap loadFromGameDir(String gameDir) {
        byte[] png = readPngBytesFromGameDir(gameDir);
        if (png == null) return null;
        try {
            return BitmapFactory.decodeByteArray(png, 0, png.length);
        } catch (RuntimeException | OutOfMemoryError e) {
            return null;
        }
    }

    private static byte[] readPngBytesFromGameDir(String gameDir) {
        if (gameDir == null || gameDir.isEmpty()) return null;
        File exe = findExe(gameDir);
        if (exe == null) return null;
        try (RandomAccessFile f = new RandomAccessFile(exe, "r")) {
            return extractLargestPngIcon(f);
        } catch (IOException | RuntimeException | OutOfMemoryError e) {
            return null;
        }
    }

    private static void saveCachedPng(Context context, byte[] png) {
        File dir = context.getFilesDir();
        if (dir == null) return;
        File tmp = new File(dir, CACHE_FILENAME + ".tmp");
        File dst = new File(dir, CACHE_FILENAME);
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(png);
            fos.flush();
        } catch (IOException | SecurityException e) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            return;
        }
        if (!tmp.renameTo(dst)) {
            //noinspection ResultOfMethodCallIgnored
            dst.delete();
            if (!tmp.renameTo(dst)) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
        }
    }

    /** Case-insensitive lookup of Binaries/Win32/DMC-DevilMayCry.exe. */
    private static File findExe(String gameDir) {
        File dir = new File(gameDir);
        for (String part : new String[] { "Binaries", "Win32", "DMC-DevilMayCry.exe" }) {
            File next = childIgnoreCase(dir, part);
            if (next == null) return null;
            dir = next;
        }
        return dir.isFile() ? dir : null;
    }

    private static File childIgnoreCase(File dir, String name) {
        File direct = new File(dir, name);
        if (direct.exists()) return direct;
        String[] names = dir.list();
        if (names == null) return null;
        for (String n : names) {
            if (n.equalsIgnoreCase(name)) return new File(dir, n);
        }
        return null;
    }

    private static int u16(byte[] b, int o) {
        return (b[o] & 0xFF) | ((b[o + 1] & 0xFF) << 8);
    }

    private static int u32(byte[] b, int o) {
        return (b[o] & 0xFF) | ((b[o + 1] & 0xFF) << 8)
                | ((b[o + 2] & 0xFF) << 16) | ((b[o + 3] & 0xFF) << 24);
    }

    private static byte[] read(RandomAccessFile f, long off, int len) throws IOException {
        if (off < 0 || len < 0 || len > MAX_ICON_BYTES || off + len > f.length()) {
            throw new IOException("out of range");
        }
        byte[] b = new byte[len];
        f.seek(off);
        f.readFully(b);
        return b;
    }

    private static byte[] extractLargestPngIcon(RandomAccessFile f) throws IOException {
        byte[] dos = read(f, 0, 64);
        if (dos[0] != 'M' || dos[1] != 'Z') return null;
        int peOff = u32(dos, 0x3C);

        byte[] hdr = read(f, peOff, 24);
        if (hdr[0] != 'P' || hdr[1] != 'E' || hdr[2] != 0 || hdr[3] != 0) return null;
        int numSections = u16(hdr, 6);
        int optSize = u16(hdr, 20);

        byte[] opt = read(f, peOff + 24, optSize);
        if (u16(opt, 0) != 0x10B) return null;           /* PE32 only */
        int resRva = u32(opt, 96 + 2 * 8);                 /* data directory #2 = resources */
        if (resRva == 0) return null;

        byte[] secs = read(f, peOff + 24 + optSize, numSections * 40);
        int[][] sections = new int[numSections][];
        for (int i = 0; i < numSections; ++i) {
            int o = i * 40;
            int vsize = u32(secs, o + 8), va = u32(secs, o + 12);
            int rawSize = u32(secs, o + 16), rawPtr = u32(secs, o + 20);
            sections[i] = new int[] { va, Math.max(vsize, rawSize), rawPtr };
        }

        long resBase = rvaToOffset(sections, resRva);
        if (resBase < 0) return null;

        /* Level 1: types -> RT_ICON */
        long iconDir = findIdEntry(f, resBase, resBase, RT_ICON);
        if (iconDir < 0) return null;

        byte[] best = null;
        int bestWidth = 0;
        byte[] dirHdr = read(f, iconDir, 16);
        int count = u16(dirHdr, 12) + u16(dirHdr, 14);
        byte[] entries = read(f, iconDir + 16, count * 8);
        for (int i = 0; i < count; ++i) {
            int off = u32(entries, i * 8 + 4);
            if ((off & 0x80000000) == 0) continue;
            long langDir = resBase + (off & 0x7FFFFFFF);
            byte[] lh = read(f, langDir, 16);
            if (u16(lh, 12) + u16(lh, 14) == 0) continue;
            byte[] le = read(f, langDir + 16, 8);
            int dataOff = u32(le, 4);
            if ((dataOff & 0x80000000) != 0) continue;
            byte[] de = read(f, resBase + dataOff, 16);
            int dataRva = u32(de, 0), dataSize = u32(de, 4);
            if (dataSize < 24 || dataSize > MAX_ICON_BYTES) continue;
            long dataPos = rvaToOffset(sections, dataRva);
            if (dataPos < 0) continue;

            byte[] head = read(f, dataPos, 24);
            boolean isPng = (head[0] & 0xFF) == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G';
            if (!isPng) continue;
            int width = ((head[16] & 0xFF) << 24) | ((head[17] & 0xFF) << 16)
                    | ((head[18] & 0xFF) << 8) | (head[19] & 0xFF);
            if (width > bestWidth) {
                bestWidth = width;
                best = read(f, dataPos, dataSize);
            }
        }
        return best;
    }

    /** Returns the file offset of the subdirectory for numeric id, or -1. */
    private static long findIdEntry(RandomAccessFile f, long resBase, long dirPos, int id) throws IOException {
        byte[] h = read(f, dirPos, 16);
        int named = u16(h, 12), ids = u16(h, 14);
        byte[] e = read(f, dirPos + 16, (named + ids) * 8);
        for (int i = named; i < named + ids; ++i) {
            if (u32(e, i * 8) == id) {
                int off = u32(e, i * 8 + 4);
                if ((off & 0x80000000) == 0) return -1;
                return resBase + (off & 0x7FFFFFFF);
            }
        }
        return -1;
    }

    private static long rvaToOffset(int[][] sections, int rva) {
        long r = rva & 0xFFFFFFFFL;
        for (int[] s : sections) {
            long va = s[0] & 0xFFFFFFFFL, size = s[1] & 0xFFFFFFFFL;
            if (r >= va && r < va + size) {
                return (r - va) + (s[2] & 0xFFFFFFFFL);
            }
        }
        return -1;
    }
}
