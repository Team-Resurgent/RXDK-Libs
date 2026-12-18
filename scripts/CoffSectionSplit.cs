// Splits explicitly named sections of an i386 COFF object into one COMDAT section
// per function (code) or per symbol (data), keeping the section name.
//
// Why: clang puts every function of a `#pragma code_seg("D3DX")` (or
// __attribute__((section)), and the data_seg/const_seg/bss_seg equivalents) into
// ONE plain section per object, even with -ffunction-sections/-fdata-sections. The
// linker can only garbage-collect COMDAT sections, so a title that calls one
// D3DX function gets every function and table of that object. MSVC's /Gy gave
// each function its own COMDAT under its code_seg name; this pass makes the
// clang objects match, so --gc-sections (/OPT:REF) drops unused library code
// function by function. The section names (D3D, D3DX, DSOUND, XNET, ...) are
// unchanged, so the XBE sections are the same.
//
// What is split: sections that are not COMDAT, not debug/info/remove, whose
// name has no '$' (grouped sections such as .CRT$XCU, .XBLD$V or XPP$Class* are
// tables walked between start/end markers, and must stay whole) and is not one
// of the standard names (.text, .data, .rdata, .bss, .tls, ...). Code sections
// are cut at function symbols, data sections at every symbol. Each piece keeps
// its offset's alignment, so when every piece is kept the layout is identical.
//
// Safe because: on COFF the assembler keeps a relocation for every reference to
// a function symbol, even within one section (MS link and lld rely on that), and
// i386 data references are absolute (always relocated). References made through
// the section symbol plus an offset (jump tables, private strings) are moved to
// the piece that holds the offset. An object with anything this pass does not
// understand is left unchanged.
//
// Kept to C# 5 so Windows PowerShell 5.1's Add-Type can compile it.

using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

public static class RxdkCoffSplit
{
    const ushort MachineI386 = 0x14c;
    const uint CntCode = 0x20, CntInit = 0x40, CntUninit = 0x80;
    const uint LnkInfo = 0x200, LnkRemove = 0x800, LnkComdat = 0x1000;
    const uint AlignMask = 0x00F00000, NrelocOvfl = 0x01000000, MemDiscardable = 0x02000000;
    const byte ClassExternal = 2, ClassStatic = 3, ClassWeakExternal = 105;
    const byte SelectNoDuplicates = 1, SelectAssociative = 5;

    static readonly string[] StdNames = {
        ".text", ".data", ".rdata", ".bss", ".tls", ".drectve", ".llvm_addrsig", ".reloc",
        ".rsrc", ".sxdata", ".gfids", ".gljmp", ".giats", ".00cfg", ".voltbl", ".edata", ".idata",
        ".pdata", ".xdata"
    };
    static readonly string[] StdPrefixes = {
        ".debug", ".tls", ".CRT", ".idata", ".edata", ".pdata", ".xdata", ".eh_frame",
        ".gcc_except_table", ".ctors", ".dtors", ".init", ".fini", ".llvm", ".rsrc", ".drectve"
    };

    class Section
    {
        public byte[] Name;          // the 8 raw header bytes
        public string NameStr;
        public uint Chars;
        public uint Size;            // SizeOfRawData
        public byte[] Data;          // null for uninitialized data
        public List<Reloc> Relocs = new List<Reloc>();
        // split bookkeeping
        public int DefSym = -1;      // old index of its section-definition symbol
        public uint[] Starts;        // piece starts (null: not split)
        public int FirstNew;         // new section number of piece 0
    }

    class Reloc
    {
        public uint VA; public uint Sym; public ushort Type;
    }

    class Symbol
    {
        public byte[] Raw;           // 18 bytes
        public List<byte[]> Aux = new List<byte[]>();
        public uint Value; public short Sec; public ushort Type; public byte Class;
    }

    /// <summary>Split one object in place. Returns the number of sections that were
    /// split (0 = file left unchanged).</summary>
    public static int SplitFile(string path)
    {
        byte[] input = File.ReadAllBytes(path);
        int n;
        byte[] output = Split(input, out n);
        if (output != null) File.WriteAllBytes(path, output);
        return n;
    }

    static ushort U16(byte[] b, int o) { return (ushort)(b[o] | (b[o + 1] << 8)); }
    static uint U32(byte[] b, int o) { return (uint)(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)); }
    static void W16(byte[] b, int o, uint v) { b[o] = (byte)v; b[o + 1] = (byte)(v >> 8); }
    static void W32(byte[] b, int o, uint v) { b[o] = (byte)v; b[o + 1] = (byte)(v >> 8); b[o + 2] = (byte)(v >> 16); b[o + 3] = (byte)(v >> 24); }

    static string CStr(byte[] b, int o, int max)
    {
        int e = o;
        while (e < o + max && e < b.Length && b[e] != 0) e++;
        return Encoding.ASCII.GetString(b, o, e - o);
    }

    static bool IsCandidateName(string name)
    {
        if (name.Length == 0 || name.IndexOf('$') >= 0) return false;
        foreach (string s in StdNames) if (name == s) return false;
        foreach (string p in StdPrefixes) if (name.StartsWith(p, StringComparison.Ordinal)) return false;
        return true;
    }

    static int RelocFieldSize(ushort type)
    {
        switch (type)
        {
            case 0x06: case 0x07: case 0x0B: case 0x0C: case 0x14: return 4; // DIR32, DIR32NB, SECREL, TOKEN, REL32
            case 0x01: case 0x02: case 0x0A: return 2;                      // DIR16, REL16, SECTION
            default: return -1;
        }
    }

    static int PieceOf(uint[] starts, uint size, uint off)
    {
        // piece p holds [starts[p], starts[p+1]); an offset equal to the size (one past
        // the end) belongs to the last piece.
        int lo = 0, hi = starts.Length - 1;
        while (lo < hi)
        {
            int mid = (lo + hi + 1) / 2;
            if (starts[mid] <= off) lo = mid; else hi = mid - 1;
        }
        return lo;
    }

    static uint PieceEnd(Section s, int p) { return p + 1 < s.Starts.Length ? s.Starts[p + 1] : s.Size; }

    static uint AlignOf(uint chars)
    {
        uint a = (chars & AlignMask) >> 20;
        return a == 0 ? 16u : (1u << (int)(a - 1));
    }

    static uint AlignChars(uint chars, uint align)
    {
        uint log = 0;
        while ((1u << (int)log) < align) log++;
        return (chars & ~AlignMask) | ((log + 1) << 20);
    }

    static uint JamCrc(byte[] data, int off, int len)
    {
        uint crc = 0xFFFFFFFF;
        for (int i = 0; i < len; i++)
        {
            crc ^= data[off + i];
            for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (uint)-(int)(crc & 1));
        }
        return crc;
    }

    static List<uint> ReadUlebs(byte[] b)
    {
        var list = new List<uint>();
        int i = 0;
        while (i < b.Length)
        {
            uint v = 0; int shift = 0;
            while (true)
            {
                if (i >= b.Length) return null;
                byte x = b[i++];
                v |= (uint)(x & 0x7F) << shift;
                shift += 7;
                if ((x & 0x80) == 0) break;
                if (shift > 28) return null;
            }
            list.Add(v);
        }
        return list;
    }

    static byte[] WriteUlebs(List<uint> vals)
    {
        var ms = new MemoryStream();
        foreach (uint v0 in vals)
        {
            uint v = v0;
            do
            {
                byte x = (byte)(v & 0x7F);
                v >>= 7;
                if (v != 0) x |= 0x80;
                ms.WriteByte(x);
            } while (v != 0);
        }
        return ms.ToArray();
    }

    public static byte[] Split(byte[] f, out int splitCount)
    {
        splitCount = 0;
        if (f.Length < 20) return null;
        if (U16(f, 0) != MachineI386) return null;           // also rejects bigobj / import objects
        int nsec = U16(f, 2);
        uint symPtr = U32(f, 8);
        int nsym = (int)U32(f, 12);
        if (U16(f, 16) != 0 || symPtr == 0 || nsym == 0) return null;
        if (symPtr + 18L * nsym > f.Length) return null;
        int strOff = (int)(symPtr + 18 * nsym);
        byte[] strtab = new byte[f.Length - strOff];
        Array.Copy(f, strOff, strtab, 0, strtab.Length);

        // ---- sections
        var secs = new List<Section>();
        secs.Add(null); // 1-based
        for (int i = 0; i < nsec; i++)
        {
            int h = 20 + 40 * i;
            var s = new Section();
            s.Name = new byte[8];
            Array.Copy(f, h, s.Name, 0, 8);
            if (s.Name[0] == (byte)'/')
            {
                int so;
                if (!int.TryParse(CStr(s.Name, 1, 7), out so) || so >= strtab.Length) return null;
                s.NameStr = CStr(strtab, so, strtab.Length - so);
            }
            else s.NameStr = CStr(s.Name, 0, 8);
            s.Size = U32(f, h + 16);
            uint rawPtr = U32(f, h + 20);
            uint relPtr = U32(f, h + 24);
            int nrel = U16(f, h + 32);
            s.Chars = U32(f, h + 36);
            if (U16(f, h + 34) != 0) return null; // line numbers: not produced by clang
            if ((s.Chars & CntUninit) == 0 && s.Size > 0)
            {
                if (rawPtr == 0 || rawPtr + (long)s.Size > f.Length) return null;
                s.Data = new byte[s.Size];
                Array.Copy(f, rawPtr, s.Data, 0, s.Size);
            }
            int first = 0;
            if ((s.Chars & NrelocOvfl) != 0 && nrel == 0xFFFF)
            {
                nrel = (int)U32(f, (int)relPtr);
                first = 1;
            }
            for (int r = first; r < nrel; r++)
            {
                int ro = (int)relPtr + 10 * r;
                if (ro + 10 > f.Length) return null;
                var rel = new Reloc();
                rel.VA = U32(f, ro); rel.Sym = U32(f, ro + 4); rel.Type = U16(f, ro + 8);
                s.Relocs.Add(rel);
            }
            secs.Add(s);
        }

        // ---- symbols (index = COFF symbol index; aux slots map to null)
        var syms = new Symbol[nsym];
        for (int i = 0; i < nsym; )
        {
            int o = (int)symPtr + 18 * i;
            var y = new Symbol();
            y.Raw = new byte[18];
            Array.Copy(f, o, y.Raw, 0, 18);
            y.Value = U32(f, o + 8);
            y.Sec = (short)U16(f, o + 12);
            y.Type = U16(f, o + 14);
            y.Class = f[o + 16];
            int naux = f[o + 17];
            if (i + 1 + naux > nsym) return null;
            for (int a = 0; a < naux; a++)
            {
                byte[] aux = new byte[18];
                Array.Copy(f, o + 18 * (a + 1), aux, 0, 18);
                y.Aux.Add(aux);
            }
            syms[i] = y;
            i += 1 + naux;
        }
        foreach (var s in secs)
            if (s != null)
                foreach (var r in s.Relocs)
                    if (r.Sym >= nsym || syms[r.Sym] == null) return null;

        // Section-definition symbols: static, one aux record, in a real section.
        for (int i = 0; i < nsym; i++)
        {
            var y = syms[i];
            if (y == null || y.Class != ClassStatic || y.Aux.Count != 1 || y.Sec <= 0 || y.Sec > nsec) continue;
            if (y.Type != 0 || y.Value != 0) continue;
            var s = secs[y.Sec];
            if (s.DefSym < 0) s.DefSym = i;
        }

        // Objects holding symbol indices in places this pass does not rewrite.
        foreach (var s in secs)
            if (s != null && (s.NameStr == ".llvm.call-graph-profile" || s.NameStr.StartsWith(".llvm.", StringComparison.Ordinal)))
                return null;

        // ---- choose the sections to split and their pieces
        for (int si = 1; si <= nsec; si++)
        {
            var s = secs[si];
            if ((s.Chars & (LnkComdat | LnkInfo | LnkRemove | MemDiscardable)) != 0) continue;
            if ((s.Chars & (CntCode | CntInit | CntUninit)) == 0) continue;
            if (!IsCandidateName(s.NameStr) || s.DefSym < 0 || s.Size == 0) continue;
            bool code = (s.Chars & CntCode) != 0;
            var offs = new SortedSet<uint>();
            bool early = false;
            for (int i = 0; i < nsym; i++)
            {
                var y = syms[i];
                if (y == null || y.Sec != si || i == s.DefSym) continue;
                if (y.Class != ClassExternal && y.Class != ClassStatic) continue;
                if (y.Aux.Count != 0) continue;
                if (code && ((y.Type >> 4) & 3) != 2) continue;  // DTYPE_FUNCTION
                if (y.Value >= s.Size) continue;
                if (i < s.DefSym) early = true;  // the COMDAT leader must follow the definition
                offs.Add(y.Value);
            }
            if (early || offs.Count == 0) continue;
            var starts = new List<uint>(offs).ToArray();
            starts[0] = 0;  // piece 0 also covers anything before the first symbol
            // The relocations must not straddle a cut.
            bool ok = true;
            foreach (var r in s.Relocs)
            {
                int sz = RelocFieldSize(r.Type);
                if (sz < 0) { ok = false; break; }
                int p = PieceOf(starts, s.Size, r.VA);
                uint end = p + 1 < starts.Length ? starts[p + 1] : s.Size;
                if (r.VA + (uint)sz > end) { ok = false; break; }
            }
            if (!ok) continue;
            s.Starts = starts;
            splitCount++;
        }
        if (splitCount == 0) return null;

        // Every relocation that goes through a split section's symbol needs a known
        // field size (its in-place addend selects the piece).
        var defOf = new Dictionary<uint, Section>();
        foreach (var s in secs)
            if (s != null && s.Starts != null) defOf[(uint)s.DefSym] = s;
        foreach (var s in secs)
            if (s != null)
                foreach (var r in s.Relocs)
                    if (defOf.ContainsKey(r.Sym) && RelocFieldSize(r.Type) < 0) return null;

        // ---- new section numbering: pieces stay together, in order
        int next = 1;
        var newSecNum = new int[nsec + 1];
        for (int si = 1; si <= nsec; si++)
        {
            var s = secs[si];
            s.FirstNew = next;
            newSecNum[si] = next;
            next += s.Starts != null ? s.Starts.Length : 1;
        }
        int newNsec = next - 1;

        // ---- new symbol table (piece definitions inserted after piece 0's definition)
        var oldToNew = new uint[nsym];
        int cursor = 0;
        for (int i = 0; i < nsym; i++)
        {
            var y = syms[i];
            if (y == null) continue;
            oldToNew[i] = (uint)cursor;
            cursor += 1 + y.Aux.Count;
            if (y.Sec > 0 && y.Sec <= nsec && secs[y.Sec].DefSym == i && secs[y.Sec].Starts != null)
                cursor += 2 * (secs[y.Sec].Starts.Length - 1);
        }
        int newNsym = cursor;

        // ---- build the new sections: data + relocations, addends moved to pieces
        int total = newNsec;
        var outName = new byte[total + 1][];
        var outChars = new uint[total + 1];
        var outData = new byte[total + 1][];
        var outSize = new uint[total + 1];
        var outRel = new List<Reloc>[total + 1];
        for (int si = 1; si <= nsec; si++)
        {
            var s = secs[si];
            int pieces = s.Starts != null ? s.Starts.Length : 1;
            uint secAlign = AlignOf(s.Chars);
            for (int p = 0; p < pieces; p++)
            {
                int ns = s.FirstNew + p;
                uint start = s.Starts != null ? s.Starts[p] : 0;
                uint end = s.Starts != null ? PieceEnd(s, p) : s.Size;
                outName[ns] = s.Name;
                outSize[ns] = end - start;
                outRel[ns] = new List<Reloc>();
                if (s.Data != null)
                {
                    outData[ns] = new byte[end - start];
                    Array.Copy(s.Data, start, outData[ns], 0, end - start);
                }
                uint chars = s.Chars & ~NrelocOvfl;
                if (s.Starts != null)
                {
                    chars |= LnkComdat;
                    uint a = secAlign;
                    if (start != 0)
                    {
                        uint low = start & (uint)-(int)start;
                        if (low < a) a = low;
                    }
                    if ((s.Chars & AlignMask) != 0 || start != 0) chars = AlignChars(chars, a);
                }
                outChars[ns] = chars;
            }
        }

        var assocTo = new Dictionary<int, int>(); // old assoc child section -> new parent section number
        for (int si = 1; si <= nsec; si++)
        {
            var s = secs[si];
            Reloc prev = null; int prevPiece = -1;
            foreach (var r in s.Relocs)
            {
                int p = s.Starts != null ? PieceOf(s.Starts, s.Size, r.VA) : 0;
                uint start = s.Starts != null ? s.Starts[p] : 0;
                int ns = s.FirstNew + p;
                var nr = new Reloc();
                nr.VA = r.VA - start;
                nr.Type = r.Type;
                nr.Sym = oldToNew[r.Sym];
                Section t;
                int chosen = -1;
                if (defOf.TryGetValue(r.Sym, out t))
                {
                    if (r.Type == 0x0A)
                    {
                        // SECTION: no addend; pair it with the SECREL that precedes it.
                        chosen = (prev != null && prev.Type == 0x0B && prev.Sym == r.Sym && prev.VA + 4 == r.VA) ? prevPiece : 0;
                    }
                    else if (outData[ns] != null)
                    {
                        int fo = (int)(r.VA - start);
                        bool w = RelocFieldSize(r.Type) == 4;
                        uint addend = w ? U32(outData[ns], fo) : U16(outData[ns], fo);
                        // the addend of a 16-bit field is unsigned; a 32-bit one may be "negative"
                        uint target = addend;
                        if (w && (int)addend < 0) target = 0;
                        chosen = PieceOf(t.Starts, t.Size, target);
                        uint delta = t.Starts[chosen];
                        if (w) W32(outData[ns], fo, addend - delta); else W16(outData[ns], fo, (uint)(addend - delta));
                    }
                    else return null; // relocation in a section without data
                    nr.Sym = oldToNew[r.Sym] + (chosen == 0 ? 0u : (uint)(2 + 2 * (chosen - 1)));
                }
                // Associative COMDAT children of a split section (jump tables): follow the
                // piece that refers to them.
                var ty = syms[r.Sym];
                if (s.Starts != null && ty.Sec > 0 && ty.Sec <= nsec)
                {
                    var child = secs[ty.Sec];
                    if (child.DefSym >= 0 && (child.Chars & LnkComdat) != 0)
                    {
                        byte[] aux = syms[child.DefSym].Aux[0];
                        if (aux[14] == SelectAssociative && U16(aux, 12) == si)
                        {
                            int prevTo;
                            if (!assocTo.TryGetValue(ty.Sec, out prevTo)) assocTo[ty.Sec] = ns;
                            else if (prevTo != ns) assocTo[ty.Sec] = s.FirstNew; // shared: keep piece 0
                        }
                    }
                }
                outRel[ns].Add(nr);
                prev = r; prevPiece = chosen;
            }
        }

        // .llvm_addrsig: a ULEB128 list of symbol indices.
        for (int si = 1; si <= nsec; si++)
        {
            var s = secs[si];
            if (s.NameStr != ".llvm_addrsig" || s.Data == null) continue;
            var list = ReadUlebs(s.Data);
            if (list == null) return null;
            for (int k = 0; k < list.Count; k++)
            {
                if (list[k] >= nsym || syms[list[k]] == null) return null;
                list[k] = oldToNew[list[k]];
            }
            byte[] nd = WriteUlebs(list);
            outData[s.FirstNew] = nd;
            outSize[s.FirstNew] = (uint)nd.Length;
        }

        // ---- symbols
        var symOut = new MemoryStream();
        for (int i = 0; i < nsym; i++)
        {
            var y = syms[i];
            if (y == null) continue;
            byte[] raw = (byte[])y.Raw.Clone();
            var auxes = new List<byte[]>();
            foreach (var a in y.Aux) auxes.Add((byte[])a.Clone());
            if (y.Sec > 0 && y.Sec <= nsec)
            {
                var s = secs[y.Sec];
                int p = 0;
                uint value = y.Value;
                if (s.Starts != null && i != s.DefSym)
                {
                    p = PieceOf(s.Starts, s.Size, y.Value);
                    value = y.Value - s.Starts[p];
                }
                W32(raw, 8, value);
                W16(raw, 12, (uint)(s.FirstNew + p));
                if (i == s.DefSym && auxes.Count == 1)
                {
                    byte[] aux = auxes[0];
                    int ns = s.FirstNew;
                    W32(aux, 0, outSize[ns]);
                    W16(aux, 4, (uint)Math.Min(outRel[ns].Count, 0xFFFF));
                    if (s.Starts != null)
                    {
                        W32(aux, 8, outData[ns] != null ? JamCrc(outData[ns], 0, outData[ns].Length) : 0);
                        W16(aux, 12, 0);
                        aux[14] = SelectNoDuplicates;
                    }
                    else if ((s.Chars & LnkComdat) != 0 && aux[14] == SelectAssociative)
                    {
                        int parent = U16(aux, 12);
                        int to;
                        if (assocTo.TryGetValue(y.Sec, out to)) W16(aux, 12, (uint)to);
                        else if (parent >= 1 && parent <= nsec) W16(aux, 12, (uint)newSecNum[parent]);
                    }
                }
            }
            if (y.Class == ClassWeakExternal && auxes.Count >= 1)
            {
                uint tag = U32(auxes[0], 0);
                if (tag >= nsym || syms[tag] == null) return null;
                W32(auxes[0], 0, oldToNew[tag]);
            }
            symOut.Write(raw, 0, 18);
            foreach (var a in auxes) symOut.Write(a, 0, 18);

            // piece definitions 1..n-1 follow piece 0's definition
            if (y.Sec > 0 && y.Sec <= nsec && secs[y.Sec].DefSym == i && secs[y.Sec].Starts != null)
            {
                var s = secs[y.Sec];
                for (int p = 1; p < s.Starts.Length; p++)
                {
                    int ns = s.FirstNew + p;
                    byte[] d = (byte[])y.Raw.Clone();
                    W32(d, 8, 0);
                    W16(d, 12, (uint)ns);
                    d[17] = 1;
                    byte[] aux = new byte[18];
                    W32(aux, 0, outSize[ns]);
                    W16(aux, 4, (uint)Math.Min(outRel[ns].Count, 0xFFFF));
                    W32(aux, 8, outData[ns] != null ? JamCrc(outData[ns], 0, outData[ns].Length) : 0);
                    aux[14] = SelectNoDuplicates;
                    symOut.Write(d, 0, 18);
                    symOut.Write(aux, 0, 18);
                }
            }
        }
        byte[] symBytes = symOut.ToArray();
        if (symBytes.Length != 18 * newNsym) return null;

        // ---- write the object
        var outF = new MemoryStream();
        long pos = 20 + 40L * newNsec;
        var outRawPtr = new uint[total + 1];
        var outRelPtr = new uint[total + 1];
        for (int ns = 1; ns <= total; ns++)
        {
            if (outData[ns] != null && outData[ns].Length > 0)
            {
                pos = (pos + 3) & ~3L;
                outRawPtr[ns] = (uint)pos;
                pos += outData[ns].Length;
            }
            int nr = outRel[ns].Count;
            if (nr > 0)
            {
                outRelPtr[ns] = (uint)pos;
                pos += 10L * (nr + (nr > 0xFFFE ? 1 : 0));
            }
        }
        pos = (pos + 3) & ~3L;
        uint newSymPtr = (uint)pos;

        byte[] hdr = new byte[20];
        Array.Copy(f, 0, hdr, 0, 20);
        W16(hdr, 2, (uint)newNsec);
        W32(hdr, 8, newSymPtr);
        W32(hdr, 12, (uint)newNsym);
        outF.Write(hdr, 0, 20);
        for (int ns = 1; ns <= total; ns++)
        {
            byte[] h = new byte[40];
            Array.Copy(outName[ns], 0, h, 0, 8);
            W32(h, 16, outSize[ns]);
            W32(h, 20, outRawPtr[ns]);
            W32(h, 24, outRelPtr[ns]);
            int nr = outRel[ns].Count;
            uint chars = outChars[ns];
            if (nr > 0xFFFE) { W16(h, 32, 0xFFFF); chars |= NrelocOvfl; }
            else W16(h, 32, (uint)nr);
            W32(h, 36, chars);
            outF.Write(h, 0, 40);
        }
        for (int ns = 1; ns <= total; ns++)
        {
            if (outRawPtr[ns] != 0)
            {
                while (outF.Position < outRawPtr[ns]) outF.WriteByte(0);
                outF.Write(outData[ns], 0, outData[ns].Length);
            }
            int nr = outRel[ns].Count;
            if (nr > 0)
            {
                while (outF.Position < outRelPtr[ns]) outF.WriteByte(0);
                byte[] rb = new byte[10];
                if (nr > 0xFFFE)
                {
                    W32(rb, 0, (uint)(nr + 1)); W32(rb, 4, 0); W16(rb, 8, 0);
                    outF.Write(rb, 0, 10);
                }
                foreach (var r in outRel[ns])
                {
                    W32(rb, 0, r.VA); W32(rb, 4, r.Sym); W16(rb, 8, r.Type);
                    outF.Write(rb, 0, 10);
                }
            }
        }
        while (outF.Position < newSymPtr) outF.WriteByte(0);
        outF.Write(symBytes, 0, symBytes.Length);
        outF.Write(strtab, 0, strtab.Length);
        return outF.ToArray();
    }
}
