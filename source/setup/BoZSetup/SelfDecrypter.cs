using System.Buffers.Binary;
using System.IO.Compression;
using System.Security.Cryptography;

namespace BoZSetup;

/// <summary>
/// Turns a retail (disc) PS3 EBOOT.BIN -- an encrypted SELF -- back into the plain ELF the recomp
/// runs, the way RPCS3's unself.cpp does: AES-256-CBC with the APP key for the SELF's key
/// revision unlocks the metadata info, AES-128-CTR with that key unlocks the section table and
/// data keys, and each program segment is decrypted (AES-128-CTR), inflated when zlib-compressed,
/// and written back at its program header's file offset. NPDRM (PSN) EBOOTs are not handled.
/// </summary>
public static class SelfDecrypter
{
    // The console's APP keys are not part of this source release. Put them in app_keys.txt next to
    // the program, one per line: revision erk riv (all hexadecimal; the US disc uses revision 001C).
    static readonly Dictionary<ushort, (string Erk, string Riv)> AppKeys = LoadKeys();

    static Dictionary<ushort, (string Erk, string Riv)> LoadKeys()
    {
        var keys = new Dictionary<ushort, (string Erk, string Riv)>();
        string file = Path.Combine(AppContext.BaseDirectory, "app_keys.txt");
        if (!File.Exists(file)) return keys;
        foreach (string line in File.ReadAllLines(file))
        {
            string[] p = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (p.Length == 3) keys[Convert.ToUInt16(p[0], 16)] = (p[1], p[2]);
        }
        return keys;
    }

    static ulong U64(byte[] b, int o) => BinaryPrimitives.ReadUInt64BigEndian(b.AsSpan(o));
    static uint U32(byte[] b, int o) => BinaryPrimitives.ReadUInt32BigEndian(b.AsSpan(o));
    static ushort U16(byte[] b, int o) => BinaryPrimitives.ReadUInt16BigEndian(b.AsSpan(o));

    public static byte[] Decrypt(byte[] self)
    {
        if (self.Length < 0x100 || U32(self, 0) != 0x53434500)
            throw new InvalidDataException("This EBOOT.BIN is not a PS3 executable.");
        ushort revision = U16(self, 0x08);
        if ((revision & 0x8000) != 0) throw new InvalidDataException("Debug EBOOTs are not supported.");
        ulong metaOffset = U32(self, 0x0C);
        ulong headerLen = U64(self, 0x10);

        // Extended header (after the 0x20-byte SCE header).
        ulong appInfo = U64(self, 0x28), elfOff = U64(self, 0x30), phdrOff = U64(self, 0x38), shdrOff = U64(self, 0x40);
        uint selfType = U32(self, (int)appInfo + 0x0C);
        if (selfType == 8) throw new InvalidDataException("This is a PSN (NPDRM) EBOOT. Only the disc version is supported for now.");
        if (!AppKeys.TryGetValue(revision, out var keys))
            throw new InvalidDataException($"No key for EBOOT revision 0x{revision:X4}: add it to app_keys.txt (and check that this is the 01.00 USA disc, BLUS31314).");

        // Metadata info: AES-256-CBC with erk/riv.
        int mi = (int)metaOffset + 0x20;
        byte[] info;
        using (var aes = Aes.Create())
        {
            aes.Key = Convert.FromHexString(keys.Erk);
            info = aes.DecryptCbc(self.AsSpan(mi, 0x40), Convert.FromHexString(keys.Riv), PaddingMode.None);
        }
        if (info[0x10] != 0 || info[0x30] != 0) throw new InvalidDataException("Could not decrypt the EBOOT (wrong key).");
        byte[] metaKey = info[0x00..0x10], metaIv = info[0x20..0x30];

        // Metadata header, section headers and data keys: AES-128-CTR.
        int hs = mi + 0x40;
        byte[] headers = Ctr(metaKey, metaIv, self.AsSpan(hs, (int)headerLen - hs));
        uint sectionCount = U32(headers, 0x0C), keyCount = U32(headers, 0x10);
        int keysAt = 0x20 + (int)sectionCount * 0x30;

        // The ELF: header and program headers copied from the SELF.
        int ehdr = (int)elfOff;
        ulong phOff = U64(self, ehdr + 0x20), shOff = U64(self, ehdr + 0x28);
        ushort phEnt = U16(self, ehdr + 0x36), phNum = U16(self, ehdr + 0x38);
        ushort shEnt = U16(self, ehdr + 0x3A), shNum = U16(self, ehdr + 0x3C);
        long size = (long)shOff + shEnt * shNum;
        for (int i = 0; i < phNum; i++)
        {
            int p = (int)phdrOff + i * phEnt;
            size = Math.Max(size, (long)(U64(self, p + 0x08) + U64(self, p + 0x20)));
        }
        var elf = new byte[size];
        Array.Copy(self, ehdr, elf, 0, 0x40);
        Array.Copy(self, (int)phdrOff, elf, (long)phOff, phEnt * phNum);
        if (shdrOff != 0 && shNum != 0) Array.Copy(self, (int)shdrOff, elf, (long)shOff, shEnt * shNum);

        for (int s = 0; s < sectionCount; s++)
        {
            int h = 0x20 + s * 0x30;
            ulong dataOff = U64(headers, h), dataSize = U64(headers, h + 0x08);
            uint type = U32(headers, h + 0x10), prog = U32(headers, h + 0x14);
            uint encrypted = U32(headers, h + 0x20), keyIdx = U32(headers, h + 0x24), ivIdx = U32(headers, h + 0x28);
            uint compressed = U32(headers, h + 0x2C);
            if (type != 2 || prog >= phNum) continue;   // 2 = a program segment

            ReadOnlySpan<byte> raw = self.AsSpan((int)dataOff, (int)dataSize);
            byte[] data;
            if (encrypted == 3)
            {
                if (keyIdx >= keyCount || ivIdx >= keyCount) throw new InvalidDataException("Bad EBOOT section keys.");
                data = Ctr(headers[(keysAt + (int)keyIdx * 16)..(keysAt + (int)keyIdx * 16 + 16)],
                           headers[(keysAt + (int)ivIdx * 16)..(keysAt + (int)ivIdx * 16 + 16)], raw);
            }
            else data = raw.ToArray();

            int p = (int)phdrOff + (int)prog * phEnt;
            ulong pOff = U64(self, p + 0x08), pFilesz = U64(self, p + 0x20);
            if (compressed == 2)
            {
                using var z = new ZLibStream(new MemoryStream(data), CompressionMode.Decompress);
                using var ms = new MemoryStream();
                z.CopyTo(ms);
                data = ms.ToArray();
            }
            if ((ulong)data.Length > pFilesz) throw new InvalidDataException("An EBOOT segment is larger than expected.");
            Array.Copy(data, 0, elf, (long)pOff, data.Length);
        }
        return elf;
    }

    /// <summary>AES-128-CTR (big-endian 128-bit counter), as mbedtls aes_crypt_ctr.</summary>
    static byte[] Ctr(byte[] key, byte[] iv, ReadOnlySpan<byte> input)
    {
        using var aes = Aes.Create();
        aes.Key = key;
        var counter = (byte[])iv.Clone();
        var output = new byte[input.Length];
        var block = new byte[16];
        for (int off = 0; off < input.Length; off += 16)
        {
            aes.EncryptEcb(counter, block, PaddingMode.None);
            int n = Math.Min(16, input.Length - off);
            for (int i = 0; i < n; i++) output[off + i] = (byte)(input[off + i] ^ block[i]);
            for (int i = 15; i >= 0 && ++counter[i] == 0; i--) { }
        }
        return output;
    }
}
