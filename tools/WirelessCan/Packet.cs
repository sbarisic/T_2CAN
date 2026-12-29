using static System.Buffers.Binary.BinaryPrimitives;

namespace WirelessCan;

public readonly record struct Header(ulong Cursor, ulong Lost, ulong UptimeUs, uint Boot,
    uint State, uint LostA, uint LostB, uint OverrunA, uint OverrunB, uint GapsA, uint GapsB)
{
    public static Header Parse(ReadOnlySpan<byte> b)
    {
        if (b.Length < 64 || !b[..4].SequenceEqual("T2C1"u8) ||
            ReadUInt16LittleEndian(b[4..]) != 64 || b.Length > 3904 ||
            b.Length != 64 + 24 * ReadUInt16LittleEndian(b[6..]))
            throw new InvalidDataException("Invalid T2C1 packet");
        return new(ReadUInt64LittleEndian(b[8..]), ReadUInt64LittleEndian(b[16..]),
            ReadUInt64LittleEndian(b[24..]), ReadUInt32LittleEndian(b[32..]),
            ReadUInt32LittleEndian(b[36..]), ReadUInt32LittleEndian(b[40..]),
            ReadUInt32LittleEndian(b[44..]), ReadUInt32LittleEndian(b[48..]),
            ReadUInt32LittleEndian(b[52..]), ReadUInt32LittleEndian(b[56..]),
            ReadUInt32LittleEndian(b[60..]));
    }
}

public readonly ref struct CanRecord
{
    readonly ReadOnlySpan<byte> bytes;
    public CanRecord(ReadOnlySpan<byte> record)
    {
        bytes = record;
        if (bytes.Length != 24 || Dlc > 8 || Id > (Extended ? 0x1fffffffu : 0x7ffu))
            throw new InvalidDataException("Invalid CAN record");
    }

    public ulong Microseconds => ReadUInt64LittleEndian(bytes);
    public uint Id => ReadUInt32LittleEndian(bytes[8..]);
    public ushort Sequence => ReadUInt16LittleEndian(bytes[12..]);
    public byte Dlc => bytes[14];
    public byte Flags => bytes[15];
    public char Bus => (Flags & 1) == 0 ? 'A' : 'B';
    public bool Extended => (Flags & 2) != 0;
    public bool Remote => (Flags & 4) != 0;
    public string Kind => (Flags & 0x38) switch
    {
        0 => "rx", 8 => "tx", 16 => "failed", 32 => "gap",
        _ => throw new InvalidDataException("Unknown record type")
    };
    public ReadOnlySpan<byte> Data => Remote ? [] : bytes.Slice(16, Dlc);
}
