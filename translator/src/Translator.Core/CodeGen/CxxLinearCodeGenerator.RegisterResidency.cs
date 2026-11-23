using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Translator.Core.Analysis;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    /// <summary>
    /// Guest register residency for one emitted function body: C++ locals are authoritative between call boundaries (host regs), synced via flush/reload at each one.
    /// Emitted twice, a recording pass then the real pass, so any register reference outside the recorded set fails loud instead of silently reading stale <c>ctx-&gt;</c> state.
    /// </summary>
    private sealed class RegisterResidency
    {
        private readonly bool _recording;
        private readonly bool _splitCr;
        private readonly byte _crEntryNoUnpackMask;
        private readonly SortedSet<int> _gprs = new();
        private readonly SortedSet<int> _fprs = new();
        private readonly SortedSet<int> _writtenGprs = new();
        private readonly SortedSet<int> _writtenFprs = new();
        private bool _cr;
        private byte _crFields;
        private bool _ctr;
        private bool _xer;
        private bool _writesCr;
        private byte _writtenCrFields;
        private bool _writesCtr;
        private bool _writesXer;

        private RegisterResidency(bool recording, bool splitCr, byte crEntryNoUnpackMask)
        {
            _recording = recording;
            _splitCr = splitCr;
            _crEntryNoUnpackMask = crEntryNoUnpackMask;
        }

        public static RegisterResidency CreateRecorder(bool splitCr = false, byte crEntryNoUnpackMask = 0) =>
            new(true, splitCr, crEntryNoUnpackMask);

        public RegisterResidency Snapshot()
        {
            var snapshot = new RegisterResidency(false, _splitCr, _crEntryNoUnpackMask);
            snapshot._gprs.UnionWith(_gprs);
            snapshot._fprs.UnionWith(_fprs);
            snapshot._writtenGprs.UnionWith(_writtenGprs);
            snapshot._writtenFprs.UnionWith(_writtenFprs);
            snapshot._cr = _cr;
            snapshot._crFields = _crFields;
            snapshot._ctr = _ctr;
            snapshot._xer = _xer;
            snapshot._writesCr = _writesCr;
            snapshot._writtenCrFields = _writtenCrFields;
            snapshot._writesCtr = _writesCtr;
            snapshot._writesXer = _writesXer;
            return snapshot;
        }

        public bool SplitCr => _splitCr;

        public bool IsEmpty => _gprs.Count == 0 && _fprs.Count == 0 && !_cr && _crFields == 0 && !_ctr && !_xer;

        public static string GprLocal(int index) => GprRegisterName(index);
        public static string FprLocal(int index) => FprRegisterName(index);
        public const string CrLocal = "cr";
        public static string CrFieldLocal(int field) => $"cr{field & 7}";
        public const string CtrLocal = "ctr";
        public const string XerLocal = "xer";

        public IEnumerable<string> DeclaredLocalNames
        {
            get
            {
                foreach (var gpr in _gprs) yield return GprLocal(gpr);
                foreach (var fpr in _fprs) yield return FprLocal(fpr);
                if (_splitCr)
                {
                    for (var field = 0; field < 8; ++field)
                    {
                        if ((_crFields & (1 << field)) != 0) yield return CrFieldLocal(field);
                    }
                }
                else if (_cr)
                {
                    yield return CrLocal;
                }
                if (_ctr) yield return CtrLocal;
                if (_xer) yield return XerLocal;
            }
        }

        public string Gpr(int index, bool written)
        {
            Track(_gprs, _writtenGprs, index, written, "r");
            return GprLocal(index);
        }

        /// <summary>Scalar (PS0) view of a localized FPR.</summary>
        public string FprScalar(int index, bool written)
        {
            Track(_fprs, _writtenFprs, index, written, "f");
            return FprScalarLocalName(index);
        }

        /// <summary>Whole <c>PPC_FPR</c> value of a localized FPR.</summary>
        public string FprStorage(int index, bool written)
        {
            Track(_fprs, _writtenFprs, index, written, "f");
            return FprLocal(index);
        }

        public string Cr(bool written)
        {
            if (_splitCr)
            {
                throw new InvalidOperationException(
                    "Split-CR residency requires per-field CrField/CrPackedExpression helpers instead of Cr().");
            }
            if (_recording)
            {
                _cr = true;
                _writesCr |= written;
            }
            else if (!_cr || (written && !_writesCr))
            {
                throw new InvalidOperationException(
                    "Register residency did not localize cr for this function body.");
            }

            return CrLocal;
        }

        public string CrField(int field, bool written)
        {
            var idx = field & 7;
            var bit = (byte)(1 << idx);
            if (_recording)
            {
                _crFields |= bit;
                if (written) _writtenCrFields |= bit;
            }
            else if ((_crFields & bit) == 0 || (written && (_writtenCrFields & bit) == 0))
            {
                throw new InvalidOperationException(
                    $"Register residency did not localize cr{idx} for this function body.");
            }

            return CrFieldLocal(idx);
        }

        public string CrPackedExpression(byte fieldMask)
        {
            if (fieldMask == 0) return "0u";
            var parts = new List<string>(8);
            for (var field = 0; field < 8; ++field)
            {
                if ((fieldMask & (1 << field)) == 0) continue;
                var local = CrField(field, written: false);
                var shift = (7 - field) * 4;
                parts.Add(shift == 0 ? local : $"({local} << {shift})");
            }

            return parts.Count == 1 ? parts[0] : $"({string.Join(" | ", parts)})";
        }

        public void AppendSplitCrUnpackFromExpr(StringBuilder sb, string pad, string valueExpr, byte fieldMask)
        {
            var count = 0;
            var singleField = 0;
            for (var field = 0; field < 8; ++field)
            {
                if ((fieldMask & (1 << field)) == 0) continue;
                CrField(field, written: true);
                singleField = field;
                ++count;
            }

            if (_recording || count == 0) return;

            if (count == 1)
            {
                var shift = (7 - singleField) * 4;
                var local = CrFieldLocal(singleField);
                sb.AppendLine(shift == 0
                    ? $"{pad}{local} = static_cast<uint32_t>({valueExpr}) & 0xFu;"
                    : $"{pad}{local} = (static_cast<uint32_t>({valueExpr}) >> {shift}) & 0xFu;");
                return;
            }

            sb.AppendLine($"{pad}{{ const uint32_t cr_w = static_cast<uint32_t>({valueExpr});");
            for (var field = 0; field < 8; ++field)
            {
                if ((fieldMask & (1 << field)) == 0) continue;
                var shift = (7 - field) * 4;
                var local = CrFieldLocal(field);
                sb.AppendLine(shift == 0
                    ? $"{pad}    {local} = cr_w & 0xFu;"
                    : $"{pad}    {local} = (cr_w >> {shift}) & 0xFu;");
            }
            sb.AppendLine($"{pad}}}");
        }

        public string Ctr(bool written)
        {
            if (_recording)
            {
                _ctr = true;
                _writesCtr |= written;
            }
            else if (!_ctr || (written && !_writesCtr))
            {
                throw new InvalidOperationException(
                    "Register residency did not localize ctr for this function body.");
            }

            return CtrLocal;
        }

        /// <summary>
        /// XER, localized as one value (not just summary-overflow) because the carry helpers
        /// read/modify/write it and every integer compare reads XER.SO into its CR field.
        /// </summary>
        public string Xer(bool written)
        {
            if (_recording)
            {
                _xer = true;
                _writesXer |= written;
            }
            else if (!_xer || (written && !_writesXer))
            {
                throw new InvalidOperationException(
                    "Register residency did not localize xer for this function body.");
            }

            return XerLocal;
        }

        private void Track(SortedSet<int> referenced, SortedSet<int> written, int index, bool isWrite, string prefix)
        {
            if (_recording)
            {
                referenced.Add(index);
                if (isWrite) written.Add(index);
                return;
            }

            if (!referenced.Contains(index) || (isWrite && !written.Contains(index)))
            {
                throw new InvalidOperationException(
                    $"Register residency did not localize {prefix}{index} for this function body.");
            }
        }

        /// <summary>
        /// Entry loads. Every referenced register is loaded unconditionally:
        /// liveness-narrowed initialization is a later optimization and reading
        /// an architectural register is always well defined.
        /// </summary>
        public void AppendEntryLoads(StringBuilder sb)
        {
            if (_recording) return;
            foreach (var gpr in _gprs)
                sb.Append("    uint32_t ").Append(GprLocal(gpr)).Append(" = ctx->gpr[").Append(gpr).AppendLine("];");
            foreach (var fpr in _fprs)
                sb.Append("    PPC_FPR ").Append(FprLocal(fpr)).Append(" = ctx->fpr[").Append(fpr).AppendLine("];");
            if (_splitCr && _crFields != 0)
            {
                var unpackMask = (byte)(_crFields & ~_crEntryNoUnpackMask);
                var unpackCount = 0;
                for (var field = 0; field < 8; ++field)
                    if ((unpackMask & (1 << field)) != 0) ++unpackCount;
                if (unpackCount > 1)
                    sb.AppendLine("    const uint32_t cr_in = ctx->cr;");
                for (var field = 0; field < 8; ++field)
                {
                    var bit = (byte)(1 << field);
                    if ((_crFields & bit) == 0) continue;
                    var local = CrFieldLocal(field);
                    if ((unpackMask & bit) == 0)
                    {
                        sb.AppendLine($"    uint32_t {local} = 0u;");
                    }
                    else
                    {
                        var src = unpackCount > 1 ? "cr_in" : "ctx->cr";
                        var shift = (7 - field) * 4;
                        sb.AppendLine(shift == 0
                            ? $"    uint32_t {local} = {src} & 0xFu;"
                            : $"    uint32_t {local} = ({src} >> {shift}) & 0xFu;");
                    }
                }
            }
            else if (_cr)
            {
                sb.AppendLine($"    uint32_t {CrLocal} = ctx->cr;");
            }
            if (_ctr) sb.AppendLine($"    uint32_t {CtrLocal} = ctx->ctr;");
            if (_xer) sb.AppendLine($"    uint32_t {XerLocal} = ctx->xer;");
        }

        /// <summary>
        /// Stores the possibly-written localized registers back into
        /// <c>CpuContext</c>. Storing an unmodified register writes the same
        /// value back, so the conservative write set stays correct.
        /// </summary>
        public void AppendFlush(StringBuilder sb, string pad) => AppendFlush(sb, pad, ResidencyBoundarySync.Full);

        /// <summary>
        /// Contract-narrowed flush. Only the registers the boundary can observe
        /// or overwrite are published; see <see cref="ResidencyBoundarySync"/>
        /// for why the write set has to participate in the flush mask.
        /// </summary>
        public void AppendFlush(StringBuilder sb, string pad, ResidencyBoundarySync sync)
        {
            if (_recording) return;
            foreach (var gpr in _writtenGprs)
                if (sync.FlushesGpr(gpr))
                    sb.Append(pad).Append("ctx->gpr[").Append(gpr).Append("] = ").Append(GprLocal(gpr)).AppendLine(";");
            foreach (var fpr in _writtenFprs)
                if (sync.FlushesFpr(fpr))
                    sb.Append(pad).Append("ctx->fpr[").Append(fpr).Append("] = ").Append(FprLocal(fpr)).AppendLine(";");
            if (_splitCr)
            {
                var flushMask = (byte)(_writtenCrFields & sync.FlushCrMask);
                if (flushMask != 0)
                {
                    uint clearMask = 0;
                    var parts = new List<string>(8);
                    for (var field = 0; field < 8; ++field)
                    {
                        if ((flushMask & (1 << field)) == 0) continue;
                        var shift = (7 - field) * 4;
                        clearMask |= 0xFu << shift;
                        var local = CrFieldLocal(field);
                        parts.Add(shift == 0 ? local : $"({local} << {shift})");
                    }
                    var keepMask = ~clearMask;
                    var packed = string.Join(" | ", parts);
                    if (keepMask == 0u)
                        sb.Append(pad).Append("ctx->cr = ").Append(packed).AppendLine(";");
                    else
                        sb.Append(pad).Append($"ctx->cr = (ctx->cr & 0x{keepMask:X8}u) | ").Append(packed).AppendLine(";");
                }
            }
            else if (_writesCr && sync.FlushesCr)
            {
                sb.Append(pad).AppendLine($"ctx->cr = {CrLocal};");
            }
            if (_writesCtr && sync.FlushesCtr) sb.Append(pad).AppendLine($"ctx->ctr = {CtrLocal};");
            if (_writesXer && sync.FlushesXer) sb.Append(pad).AppendLine($"ctx->xer = {XerLocal};");
        }

        /// <summary>
        /// Reloads the full localized set after a boundary returns, unconditionally: a callee can
        /// change any volatile register and a nonvolatile one too if it restores it itself.
        /// </summary>
        public void AppendReload(StringBuilder sb, string pad) => AppendReload(sb, pad, ResidencyBoundarySync.Full);

        /// <summary>Contract-narrowed reload.</summary>
        public void AppendReload(StringBuilder sb, string pad, ResidencyBoundarySync sync)
        {
            if (_recording) return;
            foreach (var gpr in _gprs)
                if (sync.ReloadsGpr(gpr))
                    sb.Append(pad).Append(GprLocal(gpr)).Append(" = ctx->gpr[").Append(gpr).AppendLine("];");
            foreach (var fpr in _fprs)
                if (sync.ReloadsFpr(fpr))
                    sb.Append(pad).Append(FprLocal(fpr)).Append(" = ctx->fpr[").Append(fpr).AppendLine("];");
            if (_splitCr)
            {
                var reloadMask = (byte)(_crFields & sync.ReloadCrMask);
                if (reloadMask != 0)
                {
                    var count = 0;
                    var singleField = 0;
                    for (var field = 0; field < 8; ++field)
                    {
                        if ((reloadMask & (1 << field)) == 0) continue;
                        singleField = field;
                        ++count;
                    }
                    if (count == 1)
                    {
                        var shift = (7 - singleField) * 4;
                        var local = CrFieldLocal(singleField);
                        sb.Append(pad).AppendLine(shift == 0
                            ? $"{local} = ctx->cr & 0xFu;"
                            : $"{local} = (ctx->cr >> {shift}) & 0xFu;");
                    }
                    else
                    {
                        sb.Append(pad).AppendLine("{ const uint32_t cr_r = ctx->cr;");
                        for (var field = 0; field < 8; ++field)
                        {
                            if ((reloadMask & (1 << field)) == 0) continue;
                            var shift = (7 - field) * 4;
                            var local = CrFieldLocal(field);
                            sb.Append(pad).AppendLine(shift == 0
                                ? $"    {local} = cr_r & 0xFu;"
                                : $"    {local} = (cr_r >> {shift}) & 0xFu;");
                        }
                        sb.Append(pad).AppendLine("}");
                    }
                }
            }
            else if (_cr && sync.ReloadsCr)
            {
                sb.Append(pad).AppendLine($"{CrLocal} = ctx->cr;");
            }
            if (_ctr && sync.ReloadsCtr) sb.Append(pad).AppendLine($"{CtrLocal} = ctx->ctr;");
            if (_xer && sync.ReloadsXer) sb.Append(pad).AppendLine($"{XerLocal} = ctx->xer;");
        }
    }

    /// <summary>
    /// Which localized registers one call boundary must sync. Flush mask is <c>read-before-write | possible-write</c>, not just callee reads, or an unflushed possibly-written register reloads stale.
    /// Reload mask is the callee's possible-write mask (transitive union, not net effect); safe even for a spill/restore, which just re-reads a value already restored to what this frame flushed.
    /// Falls back to <see cref="Full"/> without a precise contract (missing, full-fence, indirect, or CpuContext-touching marshalling).
    /// </summary>
    internal sealed record ResidencyBoundarySync(
        uint FlushGprMask,
        uint FlushFprMask,
        byte FlushCrMask,
        bool FlushesCtr,
        uint ReloadGprMask,
        uint ReloadFprMask,
        byte ReloadCrMask,
        bool ReloadsCtr,
        bool FlushesXer = false,
        bool ReloadsXer = false)
    {
        public bool FlushesCr => FlushCrMask != 0;
        public bool ReloadsCr => ReloadCrMask != 0;

        public static ResidencyBoundarySync Full { get; } = new(
            uint.MaxValue, uint.MaxValue, byte.MaxValue, true,
            uint.MaxValue, uint.MaxValue, byte.MaxValue, true,
            FlushesXer: true, ReloadsXer: true);

        /// <summary>
        /// Fast arm of a state-free call site (explicit-state ABI, locals carry args/results) still flushes r1 and XER unconditionally, since a guest gather-pipe store can trigger GX HLE mid-call servicing a VI retrace or OS alarm whose handlers read them architecturally.
        /// Flush-only; the slow arm (<c>InvokeDirectCpu</c>) keeps a full <see cref="Full"/> pair.
        /// </summary>
        public static ResidencyBoundarySync StateFreeResidentOuter { get; } = new(
            FlushGprMask: 1u << 1,
            FlushFprMask: 0u,
            FlushCrMask: 0,
            FlushesCtr: false,
            ReloadGprMask: 0u,
            ReloadFprMask: 0u,
            ReloadCrMask: 0,
            ReloadsCtr: false,
            FlushesXer: true,
            ReloadsXer: false);

        public bool FlushesGpr(int index) => (FlushGprMask & (1u << index)) != 0;
        public bool FlushesFpr(int index) => (FlushFprMask & (1u << index)) != 0;
        public bool ReloadsGpr(int index) => (ReloadGprMask & (1u << index)) != 0;
        public bool ReloadsFpr(int index) => (ReloadFprMask & (1u << index)) != 0;

        public bool IsFull =>
            FlushGprMask == uint.MaxValue && FlushFprMask == uint.MaxValue && FlushCrMask == byte.MaxValue && FlushesCtr &&
            ReloadGprMask == uint.MaxValue && ReloadFprMask == uint.MaxValue && ReloadCrMask == byte.MaxValue && ReloadsCtr &&
            FlushesXer && ReloadsXer;

        /// <summary>
        /// Adds a register class back to both masks, for call sites that emit their own architectural
        /// <c>CpuContext</c> traffic (paired-single return normalization) the callee contract omits.
        /// </summary>
        public ResidencyBoundarySync WithFpr(int index) => this with
        {
            FlushFprMask = FlushFprMask | (1u << index),
            ReloadFprMask = ReloadFprMask | (1u << index)
        };

        public bool IsEmpty =>
            FlushGprMask == 0 && FlushFprMask == 0 && FlushCrMask == 0 && !FlushesCtr &&
            ReloadGprMask == 0 && ReloadFprMask == 0 && ReloadCrMask == 0 && !ReloadsCtr &&
            !FlushesXer && !ReloadsXer;

        /// <summary>
        /// Boundary set for a non-guest helper's implicit <c>CpuContext</c> effects, from
        /// <see cref="Translator.Core.Analysis.GuestHelperEffectCatalog"/>. Explicit argument/destination registers
        /// need no sync; unknown helpers catalog as complete boundaries and arrive as full masks; a pure helper is empty.
        /// </summary>
        public static ResidencyBoundarySync FromHelperEffect(Translator.Core.Analysis.GuestHelperEffect effect) => new(
            FlushGprMask: effect.GprReadMask | effect.GprWriteMask,
            FlushFprMask: effect.FprReadMask | effect.FprWriteMask,
            FlushCrMask: (byte)(effect.CrReadMask | effect.CrWriteMask),
            FlushesCtr: effect.ReadsCtr || effect.WritesCtr,
            ReloadGprMask: effect.GprWriteMask,
            ReloadFprMask: effect.FprWriteMask,
            ReloadCrMask: effect.CrWriteMask,
            ReloadsCtr: effect.WritesCtr,
            FlushesXer: effect.ReadsXer || effect.WritesXer,
            ReloadsXer: effect.WritesXer);

        /// <summary>
        /// r1 flushes unconditionally: typed native stubs derive their contract from a host signature and can't see the body re-enter guest code via HLE interrupt delivery, whose callback chains build frames from <c>ctx-&gt;gpr[1]</c>.
        /// A stale r1 once let such a callback overwrite a live frame's save area (return address landed in nw4r::ef's saved r29 at postVRetrace, 0x80210050, as a wild read). Flush-only; caller keeps its stack pointer.
        /// </summary>
        private const uint StackPointerFlushMask = 1u << 1;

        public static ResidencyBoundarySync FromCalleeContract(GuestAbiContract contract)
        {
            if (contract.HasFullSynchronizationFence) return Full;
            return new ResidencyBoundarySync(
                FlushGprMask: contract.GprReadBeforeWriteMask | contract.GprPossibleWriteMask |
                              StackPointerFlushMask,
                FlushFprMask: contract.FprReadBeforeWriteMask | contract.FprPossibleWriteMask,
                FlushCrMask: (byte)(contract.CrReadBeforeWriteMask | contract.CrPossibleWriteMask),
                FlushesCtr: contract.ReadsCtrBeforeWrite || contract.MayWriteCtr,
                ReloadGprMask: contract.GprPossibleWriteMask,
                ReloadFprMask: contract.FprPossibleWriteMask,
                ReloadCrMask: contract.CrPossibleWriteMask,
                ReloadsCtr: contract.MayWriteCtr,
                // Flushed unconditionally for the same reason as r1: interrupt handlers read XER.SO out
                // of the architectural copy. Reload stays contract-driven so a handler can't clobber it.
                FlushesXer: true,
                ReloadsXer: contract.MayWriteXer);
        }
    }

    /// <summary>
    /// Ambient residency for the body being emitted. Thread-local, not an explicit parameter, since threading one through 30+ static formatting helpers risks a missed path silently reading stale <c>ctx-&gt;gpr[N]</c>; also keeps parallel per-function emission independent.
    /// </summary>
    [ThreadStatic]
    private static RegisterResidency? _activeResidency;

    private static void AppendFlush(StringBuilder sb, string pad)
    {
        if (_activeResidency is { } residency) residency.AppendFlush(sb, pad);
    }

    private static void AppendReload(StringBuilder sb, string pad)
    {
        if (_activeResidency is { } residency) residency.AppendReload(sb, pad);
    }

    private static void AppendFlush(StringBuilder sb, string pad, ResidencyBoundarySync sync)
    {
        if (_activeResidency is { } residency) residency.AppendFlush(sb, pad, sync);
    }

    private static void AppendReload(StringBuilder sb, string pad, ResidencyBoundarySync sync)
    {
        if (_activeResidency is { } residency) residency.AppendReload(sb, pad, sync);
    }

    /// <summary>
    /// Resolves the boundary sync set for a direct guest call, falling back to <see cref="ResidencyBoundarySync.Full"/> when narrowing is disabled, residency is inactive, the callee has no contract or a full-sync fence, or a mod could replace the callee with a re-translation this body's contract doesn't describe.
    /// </summary>
    private static ResidencyBoundarySync ResolveDirectCallBoundarySync(
        uint target,
        IReadOnlyDictionary<uint, GuestAbiContract> guestAbiContracts,
        IReadOnlySet<uint> modOverridableCallTargets)
    {
        if (_activeResidency is null ||
            modOverridableCallTargets.Contains(target) ||
            !guestAbiContracts.TryGetValue(target, out var contract))
        {
            return ResidencyBoundarySync.Full;
        }

        return ResidencyBoundarySync.FromCalleeContract(contract);
    }

    /// <summary>
    /// Removes an explicit helper destination register from a helper-effect
    /// reload mask. The destination local holds the helper's return value; the
    /// implicit-context reload must not overwrite it.
    /// </summary>
    private static ResidencyBoundarySync ExcludeDestinationFromReload(
        ResidencyBoundarySync sync,
        string? destination)
    {
        if (string.IsNullOrWhiteSpace(destination))
        {
            return sync;
        }

        var baseName = GetRegisterBaseName(destination);
        if (baseName.Length > 1 && baseName[0] is 'r' or 'R' &&
            int.TryParse(baseName.AsSpan(1), out var gpr) && gpr is >= 0 and < 32)
        {
            return sync with { ReloadGprMask = sync.ReloadGprMask & ~(1u << gpr) };
        }

        if (baseName.Length > 1 && baseName[0] is 'f' or 'F' &&
            int.TryParse(baseName.AsSpan(1), out var fpr) && fpr is >= 0 and < 32)
        {
            return sync with { ReloadFprMask = sync.ReloadFprMask & ~(1u << fpr) };
        }

        if (baseName.Equals("cr", StringComparison.OrdinalIgnoreCase))
        {
            return sync with { ReloadCrMask = 0 };
        }

        if (baseName.Equals("ctr", StringComparison.OrdinalIgnoreCase))
        {
            return sync with { ReloadsCtr = false };
        }

        if (baseName.Equals("xer", StringComparison.OrdinalIgnoreCase))
        {
            return sync with { ReloadsXer = false };
        }

        return sync;
    }

    /// <summary>
    /// Rejects a residency whose local names would shadow an emitted temporary. A guard against a
    /// future naming change, not an expected condition, since <see cref="IsCpuRegisterNoLocalNeeded"/>
    /// already keeps machine register names out of the ordinary local set.
    /// </summary>
    private static void RequireResidencyNamesAreFree(
        RegisterResidency residency,
        uint entryPoint,
        IEnumerable<string> emittedLocalNames)
    {
        var taken = new HashSet<string>(emittedLocalNames, StringComparer.Ordinal);
        var collisions = residency.DeclaredLocalNames.Where(taken.Contains).ToArray();
        if (collisions.Length != 0)
        {
            throw new InvalidOperationException(
                $"Register residency local name(s) {string.Join(", ", collisions)} collide with an existing " +
                $"local in 0x{entryPoint:X8}.");
        }
    }
}
