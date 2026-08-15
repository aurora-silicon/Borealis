AURORADBG_NOT_IMPORTABLE = 'AST-filtered snapshot exec-ed into run_guest\'s globals by windows_debug_preload.load(); it imports m1n1.proxy, which only exists once the proxyclient is on sys.path'
import bisect
import datetime as _datetime
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path
from m1n1.proxy import GUARD, ProxyCommandError
from m1n1.sysreg import DBGBCR, DBGBCRn_EL1, DBGBVRn_EL1, TCR_EL12, TTBR0_EL12, TTBR1_EL12, VBAR_EL12
_PDB_GLOB = 'build/**/symbols/**/ntkrnlmp.pdb'
_VECTORS_RVA = 6486016
_KERNEL_WINDOW = 33554432
_CANONICAL_MASK = 18446462598732840960
_M1N1_PCPU_LINK_OFFSET = 853888
_M1N1_PCPU_STRIDE = 2048
_M1N1_PCPU_FIELDS = {'ipi_queued': (0, 4), 'ipi_pending': (4, 4), 'native_doorbell_posted': (2012, 1), 'carrier_delivery_proven': (2019, 1), 'carrier_iar_count': (2024, 4), 'carrier_eoi_count': (2028, 4), 'guest_ipi_send_count': (2032, 4), 'guest_ipi_tag_take_count': (2036, 4), 'guest_ipi_event_emit_count': (2040, 4), 'guest_ipi_commit_count': (2044, 4)}
_previous_snapshot = None
_last_snapshot_path = None
_THREAD_STATE = {0: 'Initialized', 1: 'Ready', 2: 'Running', 3: 'Standby', 4: 'Terminated', 5: 'Waiting', 6: 'Transition', 7: 'DeferredReady', 8: 'GateWait', 9: 'ProcessSwap'}
_WAIT_REASON = {0: 'Executive', 1: 'FreePage', 2: 'PageIn', 3: 'PoolAllocation', 4: 'DelayExecution', 5: 'Suspended', 6: 'UserRequest', 7: 'WrExecutive', 8: 'WrFreePage', 9: 'WrPageIn', 10: 'WrPoolAllocation', 11: 'WrDelayExecution', 12: 'WrSuspended', 13: 'WrUserRequest', 14: 'WrEventPair', 15: 'WrQueue', 16: 'WrLpcReceive', 17: 'WrLpcReply', 18: 'WrVirtualMemory', 19: 'WrPageOut', 20: 'WrRendezvous', 21: 'WrKeyedEvent', 22: 'WrTerminated', 23: 'WrProcessInSwap', 24: 'WrCpuRateControl', 25: 'WrCalloutStack', 26: 'WrKernel', 27: 'WrResource', 28: 'WrPushLock', 29: 'WrMutex', 30: 'WrQuantumEnd', 31: 'WrDispatchInt', 32: 'WrPreempted', 33: 'WrYieldExecution', 34: 'WrFastMutex', 35: 'WrGuardedMutex', 36: 'WrRundown', 37: 'WrAlertByThreadId', 38: 'WrDeferredPreempt', 39: 'WrPhysicalFault', 40: 'WrIoRing', 41: 'WrMdlCache', 42: 'WrRcu'}
_DEVNODE_STATE = {768: 'Unspecified', 769: 'Uninitialized', 770: 'UninitializedPending', 771: 'InitializedPending', 772: 'Initialized', 773: 'DriversAdded', 774: 'ResourcesAssigned', 775: 'StartPending', 776: 'StartCompletion', 777: 'StartPostWork', 778: 'Started', 779: 'QueryStopped', 780: 'Stopped', 781: 'RestartCompletion', 782: 'EnumeratePending', 783: 'EnumerateCompletion', 784: 'AwaitingQueuedDeletion', 785: 'AwaitingQueuedRemoval', 786: 'QueryRemoved', 787: 'RemovePendingCloses', 788: 'Removed', 789: 'DeletePendingCloses', 790: 'Deleted'}
_XHC1_GUEST_ALIAS = 1610612736
_XHC1_PHYSICAL_BASE = 47280816128
_XHC1_ALIAS_SIZE = 65536
_XHC1_HCCPARAMS1_OFFSET = 16
_XHC2_GUEST_ALIAS = 1627389952
_XHC2_PHYSICAL_BASE = 64460685312
_XHC2_ALIAS_SIZE = 65536
_MTP_STAGING_GUEST_ALIAS = 25165824
_MTP_STAGING_PHYSICAL_BASE = 1100048498688
_MTP_STAGING_SIZE = 1048576
_MTP_PAD_PATCH_RVA = 8152
_MTP_PAD_PATCH_ORIGINAL = 872415400
_MTP_PAD_PATCH_REPLACEMENT = 335544325
_MTP_PAD_PATCH_MODULE = 'applemtphid.sys'
_mtp_pad_patch_state = {'done': False, 'failed': None}
_MTP_DOCKCHANNEL_IRQ_BASE = 11436900352
_MTP_DOCKCHANNEL_CONFIG_BASE = 11437015040
_MTP_DOCKCHANNEL_DATA_BASE = 11437031424
_MTP_DOCKCHANNEL_WINDOW = 4096
_ATCPHY_PORT_RIGHT = 2
_ATCPHY_MODE_USB3 = 2
_ATCPHY_BLOCK_CORE = 1
_P_ATCPHY_APPLY_MODE = 5376
_P_ATCPHY_GET_REG_BASE = 5379
_P_ATCPHY_ARM_GUEST_MODE = 5380
_P_ATCPHY_READ_ORIENTATION = 5381
_ATCPHY_ORIENT_READ_FAILED = 18446744073709551615
_ATCPHY_PIPE_POLICY_SWITCH = 1
_ATCPHY_PIPE_POLICY_DEFER = 2
_ATCPHY_PORT_LEFT_BOOT = 1
_ATCPHY_MODE_USB2 = 1
_ATCPHY_BLOCK_AXI2AF = 3

def _wireless_helper():
    """Import m1n1's reservation-derivation helper, on demand.

    Imported lazily rather than at module scope on purpose: this module also
    installs the xHCI stage-2 MMIO alias every Windows boot depends on, so an
    m1n1 checkout too old to have proxyclient/m1n1/wireless_handoff.py must
    fail only the wireless path, never every other profile's boot.

    The helper lives in the m1n1 tree so the formula the launcher runs and the
    canonical formula m1n1's own C validator enforces are versioned together
    (m1n1 commit 37dd2625 or later).
    """
    try:
        import m1n1.wireless_handoff as helper
    except ImportError as exc:
        raise RuntimeError('the m1n1 checkout has no proxyclient/m1n1/wireless_handoff.py (needs commit 37dd2625 or later); the wireless SID-1 reservation cannot be derived and the handoff must not be installed') from exc
    return helper

def _derive_wireless_reservation():
    """Derive the SID-1 reservation the way Mu's PEI will, and prove agreement.

    m1n1 installs the handoff before Mu exists, so neither side can be told the
    address; both derive it from the same boot_args fields.  Mu's copy of the
    formula is NtasiDeriveWirelessReservation() in the Mu target package,
    Silicon/Apple/T602XFamilyPkg/Library/MemoryInitPeiLib/MemoryInitPeiLib.c.

    The two structs involved are NOT the same struct, which is why this is
    computed from both:

      * ``u.ba`` is m1n1's own live boot_args, read from the device.  m1n1's
        device-side wlan_validate_reservation() recomputes the canonical base
        from exactly these fields and refuses anything else.
      * ``hv.tba`` is the guest boot_args the hypervisor already wrote into
        guest memory (HV.load_raw() runs before this ``-m`` module), so it is
        literally what Mu's EarlySetup() will parse:
        PcdSystemMemoryBase = tba.phys_base, PcdSystemMemorySize =
        tba.mem_size, and mem_size_actual straight from the revision union.

    m1n1.wireless_handoff.derive_agreed_reservation() raises loudly if the two
    ever disagree instead of silently picking one.
    """
    helper = _wireless_helper()
    m1n1_view = helper.boot_args_view(u.ba, 'm1n1 boot_args')
    mu_view = helper.boot_args_view(hv.tba, 'Mu guest boot_args')
    agreed = helper.derive_agreed_reservation(m1n1_view, mu_view)
    print(f"Windows wireless reservation derived independently by both sides: {agreed['base']:#x}+{agreed['size']:#x} (mem_size_actual={m1n1_view['mem_size_actual']:#x}, phys_top={agreed['physical_memory_top']:#x}, guest_top={agreed['guest_memory_top']:#x})")
    return agreed
_storage_milestones_module = None
_storport_forwarded_io_early = None
_xhci_capability_read_reported = False

def _read(va, size):
    try:
        return bytes(hv.readmem(va, size))
    except Exception:
        return None

def _u64(va):
    data = _read(va, 8)
    return struct.unpack('<Q', data)[0] if data and len(data) == 8 else None

def _u32(va):
    data = _read(va, 4)
    return struct.unpack('<I', data)[0] if data and len(data) == 4 else None

def _u16(va):
    data = _read(va, 2)
    return struct.unpack('<H', data)[0] if data and len(data) == 2 else None

def _u8(va):
    data = _read(va, 1)
    return data[0] if data else None

def _is_kernel_pointer(value):
    return value is not None and value & _CANONICAL_MASK == _CANONICAL_MASK

def _sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()

def _read_pe_codeview(read_at, loaded_image=False):
    """Return the PE's canonical RSDS identity using bounded PE parsing.

    ``read_at`` accepts an image-relative offset and size.  For a mapped image,
    RVAs are directly readable; for a file image, section RVAs are translated
    through the PE section table.  Arbitrary ``RSDS`` byte scans are
    intentionally not accepted as provenance.
    """

    def read_exact(offset, size, label):
        if offset < 0 or size < 0 or size > 65536:
            raise RuntimeError(f'invalid {label} range {offset:#x}+{size:#x}')
        data = read_at(offset, size)
        if data is None or len(data) != size:
            raise RuntimeError(f'short read for {label} at {offset:#x}')
        return data
    dos = read_exact(0, 64, 'DOS header')
    if dos[:2] != b'MZ':
        raise RuntimeError('kernel image has no MZ header')
    pe_offset = struct.unpack_from('<I', dos, 60)[0]
    if pe_offset < 64 or pe_offset > 1048576:
        raise RuntimeError(f'invalid PE header offset {pe_offset:#x}')
    coff = read_exact(pe_offset, 24, 'PE/COFF header')
    if coff[:4] != b'PE\x00\x00':
        raise RuntimeError('kernel image has no PE signature')
    section_count = struct.unpack_from('<H', coff, 6)[0]
    timestamp = struct.unpack_from('<I', coff, 8)[0]
    optional_size = struct.unpack_from('<H', coff, 20)[0]
    if not 1 <= section_count <= 96 or not 96 <= optional_size <= 1024:
        raise RuntimeError('kernel image has implausible PE dimensions')
    optional_offset = pe_offset + 24
    optional = read_exact(optional_offset, optional_size, 'optional header')
    magic = struct.unpack_from('<H', optional, 0)[0]
    if magic == 523:
        directory_count_offset = 108
        directory_offset = 112
    elif magic == 267:
        directory_count_offset = 92
        directory_offset = 96
    else:
        raise RuntimeError(f'unsupported PE optional-header magic {magic:#x}')
    if optional_size < directory_offset + 7 * 8:
        raise RuntimeError('PE optional header has no debug data directory')
    directory_count = struct.unpack_from('<I', optional, directory_count_offset)[0]
    if directory_count <= 6:
        raise RuntimeError('PE image declares no debug data directory')
    debug_rva, debug_size = struct.unpack_from('<II', optional, directory_offset + 6 * 8)
    image_size = struct.unpack_from('<I', optional, 56)[0]
    headers_size = struct.unpack_from('<I', optional, 60)[0]
    if not debug_rva or debug_size < 28 or debug_size > 65536:
        raise RuntimeError('PE image has an invalid debug data directory')
    sections = []
    if not loaded_image:
        section_data = read_exact(optional_offset + optional_size, section_count * 40, 'section table')
        for index in range(section_count):
            offset = index * 40
            virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from('<IIII', section_data, offset + 8)
            sections.append((virtual_address, max(virtual_size, raw_size), raw_offset, raw_size))

    def resolve_rva(rva, size, label):
        if loaded_image:
            if image_size and (rva >= image_size or size > image_size - rva):
                raise RuntimeError(f'{label} RVA lies outside the mapped image')
            return rva
        if rva < headers_size and size <= headers_size - rva:
            return rva
        for virtual_address, span, raw_offset, raw_size in sections:
            if virtual_address <= rva and size <= virtual_address + span - rva:
                delta = rva - virtual_address
                if delta > raw_size or size > raw_size - delta:
                    break
                return raw_offset + delta
        raise RuntimeError(f'cannot map {label} RVA {rva:#x}')
    debug_offset = resolve_rva(debug_rva, debug_size, 'debug directory')
    entries = read_exact(debug_offset, debug_size, 'debug directory')
    identities = []
    for offset in range(0, debug_size - 27, 28):
        entry_type = struct.unpack_from('<I', entries, offset + 12)[0]
        if entry_type != 2:
            continue
        data_size, data_rva, data_offset = struct.unpack_from('<III', entries, offset + 16)
        if data_size < 25 or data_size > 4096:
            continue
        location = resolve_rva(data_rva, data_size, 'CodeView record') if loaded_image else data_offset
        record = read_exact(location, data_size, 'CodeView record')
        if record[:4] != b'RSDS':
            continue
        guid = str(uuid.UUID(bytes_le=record[4:20])).upper()
        age = struct.unpack_from('<I', record, 20)[0]
        pdb_name = record[24:].split(b'\x00', 1)[0].decode('utf-8', errors='replace')
        identities.append({'guid': guid, 'age': age, 'pdb_name': pdb_name, 'codeview_sha256': hashlib.sha256(record).hexdigest(), 'timestamp': timestamp, 'image_size': image_size})
    if not identities:
        raise RuntimeError('PE image has no bounded RSDS CodeView record')
    unique = {(item['guid'], item['age']) for item in identities}
    if len(unique) != 1:
        raise RuntimeError('PE image has conflicting RSDS CodeView identities')
    return identities[0]

def _pe_file_provenance(path):
    path = Path(path)
    data = path.read_bytes()
    identity = _read_pe_codeview(lambda offset, size: data[offset:offset + size], loaded_image=False)
    identity.update({'source': 'captured-file', 'path': str(path), 'image_sha256': hashlib.sha256(data).hexdigest()})
    return identity

def _parse_pdb_summary(output):
    guid_match = re.search('^\\s*GUID:\\s*\\{([^}]+)\\}\\s*$', output, re.MULTILINE)
    age_match = re.search('^\\s*Age:\\s*(\\d+)\\s*$', output, re.MULTILINE)
    if not guid_match or not age_match:
        raise RuntimeError('llvm-pdbutil summary omitted PDB GUID or age')
    try:
        guid = str(uuid.UUID(guid_match.group(1))).upper()
    except ValueError as error:
        raise RuntimeError('llvm-pdbutil returned an invalid PDB GUID') from error
    return {'guid': guid, 'age': int(age_match.group(1), 10)}

def _pdb_provenance(path, pdbutil=None):
    path = Path(path)
    output = subprocess.check_output([pdbutil or _llvm_pdbutil(), 'dump', '-summary', str(path)], text=True, errors='replace')
    identity = _parse_pdb_summary(output)
    identity.update({'path': str(path), 'pdb_sha256': _sha256_file(path), 'size': path.stat().st_size})
    return identity

def _same_codeview(left, right):
    return left['guid'] == right['guid'] and left['age'] == right['age']

def _identity_label(identity):
    return f"GUID={identity['guid']} age={identity['age']}"

def _select_kernel_pdb(pe_identity, candidates, requested_mode='exact'):
    """Select one content-unique PDB and return ``(candidate, mode)``."""
    allowed = ('exact', 'public-corroboration')
    if requested_mode not in allowed:
        raise RuntimeError('WINDOWS_KERNEL_SYMBOL_MODE must be exact or public-corroboration')
    exact = [item for item in candidates if _same_codeview(pe_identity, item)]
    selected_mode = 'exact'
    eligible = exact
    if not eligible:
        if requested_mode != 'public-corroboration':
            found = ', '.join((_identity_label(item) for item in candidates)) or 'none'
            raise RuntimeError(f'no exact kernel PDB for PE {_identity_label(pe_identity)}; candidates: {found}. An age mismatch is not exact. For explicitly labelled public-name corroboration only, set WINDOWS_KERNEL_SYMBOL_MODE=public-corroboration.')
        eligible = [item for item in candidates if item['guid'] == pe_identity['guid']]
        selected_mode = 'public-corroboration'
        if not eligible:
            raise RuntimeError('public-symbol corroboration requires the PE and PDB GUID to match')
    hashes = {item['pdb_sha256'] for item in eligible}
    if len(hashes) != 1:
        raise RuntimeError(f'ambiguous {selected_mode} kernel PDBs have different SHA-256 hashes')
    selected = sorted(eligible, key=lambda item: item['path'])[0]
    return (selected, selected_mode)

def _llvm_pdbutil():
    override = os.environ.get('LLVM_PDBUTIL')
    if override:
        return override
    found = shutil.which('llvm-pdbutil')
    if found:
        return found
    candidates = sorted(Path('/opt/homebrew/Cellar').glob('llvm*/**/bin/llvm-pdbutil'))
    if candidates:
        return str(candidates[-1])
    raise RuntimeError('llvm-pdbutil not found; set LLVM_PDBUTIL')

class _KernelSymbols:

    def __init__(self):
        self.live_pe = self._live_pe_provenance()
        self.captured_pe = None
        image_override = os.environ.get('WINDOWS_KERNEL_IMAGE')
        expected_image_hash = os.environ.get('WINDOWS_KERNEL_IMAGE_SHA256')
        if image_override:
            self.captured_pe = _pe_file_provenance(image_override)
            if not _same_codeview(self.live_pe, self.captured_pe):
                raise RuntimeError(f'captured kernel PE does not match the running PE CodeView identity: live {_identity_label(self.live_pe)}, captured {_identity_label(self.captured_pe)}')
            if expected_image_hash and self.captured_pe['image_sha256'] != expected_image_hash.lower():
                raise RuntimeError('WINDOWS_KERNEL_IMAGE_SHA256 does not match captured PE')
        elif expected_image_hash:
            raise RuntimeError('WINDOWS_KERNEL_IMAGE_SHA256 requires WINDOWS_KERNEL_IMAGE')
        override = os.environ.get('WINDOWS_KERNEL_PDB')
        if override:
            matches = [Path(override)]
        else:
            matches = sorted((path for path in _REPO.glob(_PDB_GLOB) if path.is_file()))
        if not matches:
            raise RuntimeError('ntkrnlmp.pdb not found; set WINDOWS_KERNEL_PDB')
        missing = [str(path) for path in matches if not path.is_file()]
        if missing:
            raise RuntimeError(f'kernel PDB path is not a file: {missing[0]}')
        candidates = [_pdb_provenance(path) for path in matches]
        expected_pdb_hash = os.environ.get('WINDOWS_KERNEL_PDB_SHA256')
        if expected_pdb_hash:
            candidates = [item for item in candidates if item['pdb_sha256'] == expected_pdb_hash.lower()]
            if not candidates:
                raise RuntimeError('WINDOWS_KERNEL_PDB_SHA256 matches no candidate PDB')
        requested_mode = os.environ.get('WINDOWS_KERNEL_SYMBOL_MODE', 'exact')
        self.pdb_identity, self.provenance_mode = _select_kernel_pdb(self.live_pe, candidates, requested_mode=requested_mode)
        self.pdb = Path(self.pdb_identity['path'])
        if self.provenance_mode == 'exact':
            print(f"Windows kernel symbols: EXACT {_identity_label(self.live_pe)} PDB_SHA256={self.pdb_identity['pdb_sha256']}")
        else:
            print(f"*** Windows kernel symbols: PUBLIC-SYMBOL CORROBORATION ONLY; RVAs ARE NOT PROVEN EXACT ***\n    running PE: {_identity_label(self.live_pe)}\n    selected PDB: {_identity_label(self.pdb_identity)} SHA256={self.pdb_identity['pdb_sha256']}")
        self.sections = {}
        self.symbols = []
        self.by_name = {}
        self._load()

    @staticmethod
    def _live_pe_provenance():
        kernel_base, _ = _kernel_base()
        identity = _read_pe_codeview(lambda offset, size: _read(kernel_base + offset, size), loaded_image=True)
        identity.update({'source': 'running-image', 'path': None, 'image_base': kernel_base, 'image_sha256': None})
        return identity

    def _load(self):
        cache_dir = _OUT / 'pdb-cache'
        cache_dir.mkdir(parents=True, exist_ok=True)
        cache = cache_dir / f"v3-{self.pdb_identity['pdb_sha256']}.json"
        if cache.exists():
            data = json.loads(cache.read_text())
            self.sections = {int(k): v for k, v in data['sections'].items()}
            self.symbols = [(int(rva), name) for rva, name in data['symbols']]
            self.by_name = {name: rva for rva, name in self.symbols}
            return
        output = subprocess.check_output([_llvm_pdbutil(), 'dump', '-section-headers', '-publics', str(self.pdb)], text=True, errors='replace')
        lines = output.splitlines()
        for index, line in enumerate(lines):
            match = re.match('\\s*SECTION HEADER #(\\d+)', line)
            if not match:
                continue
            section = int(match.group(1))
            end = index + 4
            while end < len(lines) and (not re.match('\\s*SECTION HEADER #', lines[end])):
                end += 1
            chunk = lines[index + 1:end]
            name_line = next((item for item in chunk if ' name' in item), '<unknown> name')
            size_line = next((item for item in chunk if ' virtual size' in item))
            rva_line = next((item for item in chunk if ' virtual address' in item))
            name = name_line.strip().split(' name', 1)[0]
            size = int(size_line.strip().split()[0], 16)
            rva = int(rva_line.strip().split()[0], 16)
            execute = any(('IMAGE_SCN_MEM_EXECUTE' in item for item in lines[index:end]))
            self.sections[section] = {'name': name, 'rva': rva, 'size': size, 'execute': execute}
        pending_name = None
        records = []
        for line in lines:
            match = re.search('S_PUB32 .* `([^`]*)`', line)
            if match:
                pending_name = match.group(1)
                continue
            match = re.search('addr = (\\d+):(\\d+)', line)
            if not match or pending_name is None:
                continue
            section = int(match.group(1))
            offset = int(match.group(2), 10)
            if section in self.sections:
                records.append((self.sections[section]['rva'] + offset, pending_name))
            pending_name = None
        self.symbols = sorted(set(records))
        self.by_name = {name: rva for rva, name in self.symbols}
        cache.write_text(json.dumps({'sections': self.sections, 'symbols': self.symbols}))

    @property
    def module_label(self):
        if self.provenance_mode == 'exact':
            return 'ntoskrnl'
        return 'ntoskrnl[PUBLIC-CORROBORATION]'

    def provenance_report(self):
        return {'mode': self.provenance_mode, 'running_pe': dict(self.live_pe), 'captured_pe': dict(self.captured_pe) if self.captured_pe else None, 'pdb': dict(self.pdb_identity)}

    def exact(self, name):
        return self.by_name.get(name)

    def nearest(self, rva):
        index = bisect.bisect_right(self.symbols, (rva, '\U0010ffff')) - 1
        if index < 0:
            return None
        symbol_rva, name = self.symbols[index]
        return (name, rva - symbol_rva)

    def is_code(self, rva):
        return any((item['execute'] and item['rva'] <= rva < item['rva'] + item['size'] for item in self.sections.values()))
_symbols = None

def _get_symbols():
    global _symbols
    if _symbols is None:
        _symbols = _KernelSymbols()
    return _symbols

def _kernel_base():
    vbar = u.mrs(VBAR_EL12)

    def is_kernel_image(address):
        if _read(address, 2) != b'MZ':
            return False
        try:
            identity = _read_pe_codeview(
                lambda offset, size: _read(address + offset, size),
                loaded_image=True,
            )
        except Exception:
            return False
        return identity.get('pdb_name', '').lower() == 'ntkrnlmp.pdb'

    candidate = vbar - _VECTORS_RVA
    if is_kernel_image(candidate):
        return (candidate, vbar)
    for address in range(vbar & ~65535, max(0, vbar - _KERNEL_WINDOW), -65536):
        if is_kernel_image(address):
            return (address, vbar)
    raise RuntimeError(f'cannot derive ntoskrnl base from VBAR_EL1={vbar:#x}')

def _unicode_string(address):
    data = _read(address, 16)
    if not data or len(data) != 16:
        return None
    length, maximum, _padding, buffer = struct.unpack('<HHIQ', data)
    if not buffer or length == 0 or length > maximum or (length > 1024):
        return None
    raw = _read(buffer, length)
    return raw.decode('utf-16-le', errors='replace') if raw else None

def _loaded_modules(kernel_base):
    symbols = _get_symbols()
    list_rva = symbols.exact('PsLoadedModuleList')
    if list_rva is None:
        return []
    head = kernel_base + list_rva
    current = _u64(head)
    modules = []
    seen = set()
    while current and current != head and (current not in seen) and (len(modules) < 256):
        seen.add(current)
        dll_base = _u64(current + 48)
        image_size = _u32(current + 64)
        name = _unicode_string(current + 88)
        if _is_kernel_pointer(dll_base) and image_size and (image_size < 1073741824):
            modules.append({'name': name or '<unnamed>', 'base': dll_base, 'size': image_size})
        current = _u64(current)
    modules.sort(key=lambda item: item['base'])
    return modules

def _module_code_ranges(module):
    base = module['base']
    dos = _read(base, 64)
    if not dos or dos[:2] != b'MZ':
        return []
    pe_offset = struct.unpack_from('<I', dos, 60)[0]
    header = _read(base + pe_offset, 24)
    if not header or header[:4] != b'PE\x00\x00':
        return []
    section_count = struct.unpack_from('<H', header, 6)[0]
    optional_size = struct.unpack_from('<H', header, 20)[0]
    sections = _read(base + pe_offset + 24 + optional_size, section_count * 40)
    if not sections:
        return []
    ranges = []
    for index in range(section_count):
        offset = index * 40
        virtual_size, virtual_address = struct.unpack_from('<II', sections, offset + 8)
        characteristics = struct.unpack_from('<I', sections, offset + 36)[0]
        if characteristics & 536870912:
            ranges.append((base + virtual_address, base + virtual_address + virtual_size))
    return ranges

def _symbolize(address, kernel_base, modules, require_code=False):
    if kernel_base <= address < kernel_base + _KERNEL_WINDOW:
        symbols = _get_symbols()
        if require_code and (not symbols.is_code(address - kernel_base)):
            return None
        hit = symbols.nearest(address - kernel_base)
        if hit:
            name, displacement = hit
            return f'{symbols.module_label}!{name}+0x{displacement:x}'
        return f'{symbols.module_label}+0x{address - kernel_base:x}'
    for module in modules:
        if module['base'] <= address < module['base'] + module['size']:
            if require_code:
                code = module.setdefault('_code', _module_code_ranges(module))
                if not any((start <= address < end for start, end in code)):
                    return None
            return f"{module['name']}+0x{address - module['base']:x}"
    return None if require_code else f'0x{address:016x}'

def _bugcheck(kernel_base):
    symbols = _get_symbols()
    data_rva = symbols.exact('KiBugCheckData')
    active_rva = symbols.exact('KiBugCheckActive')
    values = []
    if data_rva is not None:
        raw = _read(kernel_base + data_rva, 40)
        if raw and len(raw) == 40:
            values = list(struct.unpack('<5Q', raw))
    active = _u32(kernel_base + active_rva) if active_rva is not None else None
    return {'active': active, 'code': values[0] if values else None, 'parameters': values[1:]}

def _thread_score(thread):
    text = ' '.join((item['symbol'] for item in thread['stack']))
    score = 0
    if thread['state'] not in ('Waiting', 'Terminated'):
        score += 10
    if thread['wait_reason'] not in ('Executive', 'WrExecutive', 'WrQueue', 'WrDelayExecution'):
        score += 5
    for needle in ('Phase', 'Pnp', 'Iop', 'Io', 'USB', 'stor', 'ACPI', 'HalExt', 'ExpWorker'):
        if needle.lower() in text.lower() or needle.lower() in (thread['start_symbol'] or '').lower():
            score += 4
    if thread['current_cpu'] is not None:
        score -= 10
    return score

def win_modules():
    """Print the currently loaded Windows kernel modules."""
    kernel_base, _ = _kernel_base()
    modules = _loaded_modules(kernel_base)
    for module in modules:
        print(f"{module['base']:#018x}-{module['base'] + module['size']:#018x} {module['name']}")
    return len(modules)

def win_cpu_states(symbols=True, max_frames=16):
    """Capture every active guest CPU with symbolized PC and backtrace.

    This is read-only apart from the existing m1n1 debug CPU-context switch.
    The caller must keep the guest paused while this function runs; the ABG
    transient HV-call wrapper provides that pause and restores the original
    running/paused state afterward.
    """
    if not isinstance(max_frames, int) or not 1 <= max_frames <= 128:
        raise ValueError('max_frames must be between 1 and 128')

    kernel_base = None
    modules = []
    symbol_error = None
    if symbols:
        try:
            kernel_base, _ = _kernel_base()
            modules = _loaded_modules(kernel_base)
        except Exception as error:
            symbol_error = f'{type(error).__name__}: {error}'

    try:
        cpu_ids = sorted({int(item.cpu_id) for item in hv.adt['/cpus']})
    except Exception:
        cpu_ids = [int(hv.ctx.cpu_id)]
    if not cpu_ids:
        cpu_ids = [int(hv.ctx.cpu_id)]

    original_cpu = int(hv.ctx.cpu_id)
    mode_names = {
        0x0: 'EL0t', 0x4: 'EL1t', 0x5: 'EL1h',
        0x8: 'EL2t', 0x9: 'EL2h', 0xD: 'EL3h',
    }

    def integer(value):
        return int(getattr(value, 'value', value))

    def symbol_for(address):
        if not symbols:
            return None
        if kernel_base is not None:
            try:
                label = _symbolize(address, kernel_base, modules)
                if label:
                    return label
            except Exception:
                pass
        try:
            return hv.addr(address)
        except Exception:
            return None

    def backtrace(ctx):
        frames = []
        frame = int(ctx.regs[29])
        link = int(ctx.elr)
        seen = set()
        while len(frames) < max_frames and frame and frame not in seen:
            seen.add(frame)
            address = int(hv.unpac(link))
            if frames:
                address -= 4
            frames.append({
                'address': address,
                'symbol': symbol_for(address),
            })
            try:
                link_pa = hv.p.hv_translate(frame + 8)
                frame_pa = hv.p.hv_translate(frame)
                if not link_pa or not frame_pa:
                    break
                link = int(hv.unpac(hv.p.read64(link_pa)))
                frame = int(hv.p.read64(frame_pa))
            except Exception as error:
                frames[-1]['unwind_error'] = f'{type(error).__name__}: {error}'
                break
        return frames

    report = {
        'original_cpu': original_cpu,
        'kernel_base': kernel_base,
        'symbols': bool(symbols and symbol_error is None),
        'symbol_error': symbol_error,
        'cpus': [],
    }
    try:
        for cpu in cpu_ids:
            try:
                hv.cpu(cpu)
                ctx = hv.ctx
                spsr = integer(ctx.spsr)
                pc = int(ctx.elr)
                label = symbol_for(pc)
                mode = spsr & 0xf
                record = {
                    'cpu': cpu,
                    'pc': pc,
                    'pc_symbol': label,
                    'pc_phys': int(ctx.elr_phys or 0),
                    'sp': [int(value) for value in ctx.sp],
                    'sp_phys': int(ctx.sp_phys or 0),
                    'fp': int(ctx.regs[29]),
                    'spsr': spsr,
                    'mode': mode_names.get(mode, f'0x{mode:x}'),
                    'daif': {
                        'D': bool(spsr & (1 << 9)),
                        'A': bool(spsr & (1 << 8)),
                        'I': bool(spsr & (1 << 7)),
                        'F': bool(spsr & (1 << 6)),
                    },
                    'esr': integer(ctx.esr),
                    'far': int(ctx.far),
                    'far_phys': int(ctx.far_phys or 0),
                    'capture_reason': getattr(getattr(hv, 'exc_reason', None), 'name', str(getattr(hv, 'exc_reason', ''))),
                    'capture_code': getattr(getattr(hv, 'exc_code', None), 'name', str(getattr(hv, 'exc_code', ''))),
                    'is_fault': bool(getattr(hv, 'is_fault', False)),
                    'registers': {f'x{index}': int(value) for index, value in enumerate(ctx.regs)},
                    'backtrace': backtrace(ctx),
                }
                if record['is_fault']:
                    record['state'] = 'FAULT'
                elif label and any(needle in label.lower() for needle in ('idle', 'wfi')):
                    record['state'] = 'WFI/IDLE'
                elif label and any(needle in label.lower() for needle in ('wait', 'flushprocesswritebuffers', 'spin')):
                    record['state'] = 'WAIT/SPIN'
                else:
                    record['state'] = 'GUEST'
            except Exception as error:
                record = {
                    'cpu': cpu,
                    'state': 'UNAVAILABLE',
                    'error': f'{type(error).__name__}: {error}',
                }
            report['cpus'].append(record)
    finally:
        try:
            hv.cpu(original_cpu)
        except Exception as error:
            report['restore_error'] = f'{type(error).__name__}: {error}'

    _say('CPU  STATE       PC                         SYMBOL')
    _say('---  ----------  -------------------------  ------------------------------')
    for record in report['cpus']:
        _say(
            f"{record['cpu']:>3}  {record['state']:<10}  "
            f"{record.get('pc', 0):#018x}  {record.get('pc_symbol') or record.get('error', '')}"
        )
    if symbol_error:
        _say(f'Symbols unavailable: {symbol_error}')
    return report

def win_threads(pattern=None, limit=30):
    """Print saved System-thread waits from the most recent win_snap()."""
    if not _previous_snapshot:
        print('No snapshot yet; run win_snap() first')
        return 0
    rows = _previous_snapshot['system_threads']
    if pattern:
        regex = re.compile(pattern, re.IGNORECASE)
        rows = [item for item in rows if regex.search(json.dumps(item))]
    rows = sorted(rows, key=_thread_score, reverse=True)[:limit]
    for thread in rows:
        stack = ' <- '.join((item['symbol'] for item in thread['stack'][:5]))
        print(f"tid={thread['tid']} {thread['state']}/{thread['wait_reason']} start={thread['start_symbol']} obj={thread['wait_object']} {stack}")
    return len(rows)

def _unicode_string(address):
    """Read an in-guest 64-bit UNICODE_STRING without trusting its terminator."""
    data = _read(address, 16)
    if not data or len(data) != 16:
        return ''
    length, maximum, pointer = struct.unpack('<HH4xQ', data)
    if not length or length > maximum or length > 16384 or (not _is_kernel_pointer(pointer)):
        return ''
    raw = _read(pointer, length)
    return raw.decode('utf-16-le', errors='replace') if raw else ''

def _cm_resource_list(address):
    """Decode the bounded CM_RESOURCE_LIST fields useful for PnP conflicts."""
    if not _is_kernel_pointer(address):
        return []
    full_count = _u32(address)
    if full_count is None or full_count > 16:
        return []
    cursor = address + 4
    resources = []
    for _ in range(full_count):
        interface_type = _u32(cursor)
        bus_number = _u32(cursor + 4)
        partial_count = _u32(cursor + 12)
        if partial_count is None or partial_count > 256:
            break
        descriptor = cursor + 16
        for index in range(partial_count):
            raw = _read(descriptor, 20)
            if not raw or len(raw) != 20:
                return resources
            resource_type, share, flags = struct.unpack_from('<BBH', raw)
            item = {
                'interface_type': interface_type,
                'bus_number': bus_number,
                'index': index,
                'type': resource_type,
                'share': share,
                'flags': flags,
            }
            if resource_type in (1, 3, 4):
                start, length = struct.unpack_from('<QI', raw, 4)
                item.update({'start': start, 'length': length,
                             'end': start + length})
            elif resource_type == 2:
                level, vector, affinity = struct.unpack_from('<IIQ', raw, 4)
                item.update({'level': level, 'vector': vector,
                             'affinity': affinity})
            else:
                item['data'] = raw[4:].hex()
            resources.append(item)
            descriptor += 20
        cursor = descriptor
    return resources

def win_pnp(pattern='PNP0D15|USBXHCI', limit=50):
    """Walk the live Windows device tree and summarize matching devnodes.

    Offsets are from this boot's public ntkrnlmp.pdb `_DEVICE_NODE` record.
    This turns the repeated xHCI StartDevice boundary check into one command.
    """
    kernel_base, _ = _kernel_base()
    root_rva = _get_symbols().exact('IopRootDeviceNode')
    if root_rva is None:
        raise RuntimeError('IopRootDeviceNode is absent from the kernel PDB')
    root = _u64(kernel_base + root_rva)
    if not _is_kernel_pointer(root):
        raise RuntimeError(f'invalid IopRootDeviceNode pointer: {root!r}')
    regex = re.compile(pattern, re.IGNORECASE) if pattern else None
    pending = [root]
    visited = set()
    matches = []
    while pending and len(visited) < 4096:
        node = pending.pop()
        if not _is_kernel_pointer(node) or node in visited:
            continue
        visited.add(node)
        sibling = _u64(node + 0)
        child = _u64(node + 8)
        if _is_kernel_pointer(sibling):
            pending.append(sibling)
        if _is_kernel_pointer(child):
            pending.append(child)
        instance = _unicode_string(node + 40)
        service = _unicode_string(node + 56)
        text_value = instance + '\n' + service
        if regex and (not regex.search(text_value)):
            continue
        row = {'node': node, 'instance': instance, 'service': service, 'state': _u32(node + 300), 'completion_status': _u32(node + 392), 'problem': _u32(node + 404), 'problem_status': _u32(node + 408), 'resource_list': _u64(node + 416), 'resource_list_translated': _u64(node + 424), 'resource_requirements': _u64(node + 440), 'boot_resources': _u64(node + 544), 'boot_resources_translated': _u64(node + 552)}
        row['resources_decoded'] = _cm_resource_list(row['resource_list_translated'])
        row['boot_resources_decoded'] = _cm_resource_list(row['boot_resources_translated'])
        matches.append(row)
        state_name = _DEVNODE_STATE.get(row['state'], str(row['state']))
        print(f"PNP {instance or '<unnamed>'} service={service or '<none>'} state={state_name} problem={row['problem']} status={row['problem_status']:#010x} completion={row['completion_status']:#010x}")
        print(f"    resources={row['resource_list']!r}/{row['resource_list_translated']!r} requirements={row['resource_requirements']!r} boot={row['boot_resources']!r}/{row['boot_resources_translated']!r}")
        if len(matches) >= limit:
            break
    print(f'PNP matches={len(matches)} visited={len(visited)}')
    return matches

def win_irq(*gsis):
    """Show Unit 0's registered line topology and resolve selected GSIVs.

    The record and line offsets are pinned by the same Windows 26200 private
    ABI checks as the HAL extension.  In particular, the state-array bounds
    prove whether a grafted descriptor retained the allocation made when
    HalpInterruptRegisterLine originally registered it.
    """
    if not gsis:
        gsis = (37, 1274)
    kernel_base, _ = _kernel_base()
    selected = _u64(kernel_base + 12649320)
    if not _is_kernel_pointer(selected):
        raise RuntimeError(f'invalid selected interrupt controller: {selected!r}')
    unit = _u32(selected + 256)
    known_type = _u32(selected + 240)
    capabilities = _u32(selected + 244)
    head = selected + 264
    current = _u64(head)
    seen = set()
    lines = []
    while current != head and current not in seen and (len(seen) < 32):
        if not _is_kernel_pointer(current):
            raise RuntimeError(f'invalid registered-line pointer: {current!r}')
        seen.add(current)
        minimum = _u32(current + 20)
        maximum = _u32(current + 24)
        gsi_base = _u32(current + 28)
        state_first = _u64(current + 40)
        state_end = _u64(current + 48)
        state_count = None
        if _is_kernel_pointer(state_first) and _is_kernel_pointer(state_end) and (state_end >= state_first) and ((state_end - state_first) % 56 == 0):
            state_count = (state_end - state_first) // 56
        row = {'address': current, 'controller': _u32(current + 16), 'minimum': minimum, 'maximum': maximum, 'gsi_base': gsi_base, 'type': _u32(current + 32), 'state_count': state_count}
        lines.append(row)
        current = _u64(current)
    if current != head:
        raise RuntimeError('registered-line list is corrupt or exceeds 32 entries')
    print(f'IRQ controller={selected:#x} unit={unit} type={known_type} capabilities={capabilities:#x} lines={len(lines)}')
    for row in lines:
        gsi_text = 'none' if row['gsi_base'] == 4294967295 else str(row['gsi_base'])
        print(f"    {row['address']:#x} ctl={row['controller']} type={row['type']} lines=[{row['minimum']},{row['maximum']}) gsi={gsi_text} states={row['state_count']}")
    for requested in gsis:
        gsi = int(requested)
        match = None
        for row in lines:
            if row['gsi_base'] == 4294967295:
                continue
            count = row['maximum'] - row['minimum']
            if row['gsi_base'] <= gsi < row['gsi_base'] + count:
                match = dict(row)
                match['line'] = row['minimum'] + gsi - row['gsi_base']
                break
        if match is None:
            print(f'IRQ GSIV {gsi}: unmapped')
        else:
            print(f"IRQ GSIV {gsi}: unit={match['controller']} line={match['line']} descriptor={match['address']:#x}")
    return {'controller': selected, 'lines': lines}
_xhci_affinity_probe = None
_xhci_affinity_armed_cpus = set()
_xhci_affinity_arm_sources = {}
_xhci_affinity_arm_failures = {}
_xhci_affinity_coverage_reported = False
_xhci_affinity_coverage_warned = False
_xhci_affinity_boot_cpu_arm_attempted = False
_XHCI_AFFINITY_BOOT_CPU = 0
_xhci_affinity_break_events = {'total': 0, 'per_cpu': {}, 'elrs': {}}
_xhci_affinity_step_events = {'total': 0, 'per_cpu': {}}
_irq_affinity_code_patch = None
_uasp_init_trace = None
_uasp_software_stream_patch = None
_uasp_queue_depth_patch = None
_uasp_full64_dma_patch = None
_uasp_oom_tags = None
_storport_oom_tags = None
_kfraise_x18_code_patch = None
_ioworkitem_emergency_patch = None
_storport_forwarded_io_patch = None
_storport_execution_probe = None

def win_capture_framebuffer(label='lock-screen', base=1116145811456, width=3024, height=1964, stride=12096):
    """Capture the J414s scanout buffer without changing guest or DCP state.

    Run this only while the hypervisor is stopped at an awake Windows screen.
    The raw file preserves the exact BGRA32 bytes used for forensic comparison;
    the PPM is a portable RGB rendering that can be viewed without Pillow.  A
    simultaneous panel photograph distinguishes Windows composition bars from
    a later DCP destination-layer/scaling problem.
    """
    base = int(base)
    width = int(width)
    height = int(height)
    stride = int(stride)
    if width <= 0 or height <= 0 or stride < width * 4:
        raise ValueError('invalid BGRA32 framebuffer geometry')
    safe_label = re.sub('[^A-Za-z0-9_.-]+', '-', str(label)).strip('-')
    if not safe_label:
        safe_label = 'framebuffer'
    stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    capture_dir = _OUT / f'{stamp}-{safe_label}-framebuffer'
    capture_dir.mkdir(parents=True, exist_ok=False)
    raw_path = capture_dir / 'screen.bgra'
    ppm_path = capture_dir / 'screen.ppm'
    metadata_path = capture_dir / 'framebuffer.json'
    raw_hash = hashlib.sha256()
    ppm_hash = hashlib.sha256()
    ppm_header = f'P6\n{width} {height}\n255\n'.encode('ascii')
    ppm_hash.update(ppm_header)
    with raw_path.open('wb') as raw_file, ppm_path.open('wb') as ppm_file:
        ppm_file.write(ppm_header)
        for row in range(height):
            scanline = bytes(hv.iface.readmem(base + row * stride, stride))
            if len(scanline) != stride:
                raise IOError(f'short framebuffer read at row {row}: {len(scanline)} != {stride}')
            raw_file.write(scanline)
            raw_hash.update(scanline)
            visible = scanline[:width * 4]
            rgb = bytearray(width * 3)
            rgb[0::3] = visible[2::4]
            rgb[1::3] = visible[1::4]
            rgb[2::3] = visible[0::4]
            ppm_file.write(rgb)
            ppm_hash.update(rgb)
    metadata = {'base': base, 'width': width, 'height': height, 'stride': stride, 'pixel_format': 'BGRA32', 'raw_size': stride * height, 'raw_sha256': raw_hash.hexdigest(), 'ppm_sha256': ppm_hash.hexdigest(), 'raw_path': str(raw_path), 'ppm_path': str(ppm_path), 'capture_note': 'Compare with a simultaneous physical panel photo: bars in this image implicate Windows composition/monitor metadata; an edge-to-edge image with physical bars implicates DCP scanout geometry.'}
    metadata_path.write_text(json.dumps(metadata, indent=2) + '\n')
    print(f"WIN FRAMEBUFFER CAPTURE {width}x{height} stride={stride} base={base:#x} raw_sha256={metadata['raw_sha256']}")
    print(f'WIN FRAMEBUFFER CAPTURE directory={capture_dir}')
    return metadata
_USB3_BUGCHECK_ARG1 = {1: ('USB3_BUGCODE_URB_REUSE', 'client driver re-used an URB it had already sent', ('optional IRP', 'URB', 'client device object')), 2: ('USB3_BUGCODE_BOOT_DEVICE_FAILED', 'A BOOT OR PAGING DEVICE FAILED RE-ENUMERATION', ('PDO of the boot device', 'reserved', 'reserved')), 3: ('USB3_BUGCODE_URB_CORRUPTED', 'client driver sent a corrupted URB', ('optional IRP', 'corrupted URB', 'client device object')), 2048: ('USB3_BUGCODE_STREAMS_IRQL', 'open static streams at IRQL > PASSIVE', ('IRQL', 'IRP', 'device object')), 2049: ('USB3_BUGCODE_STREAMS_NOT_QUERIED', 'static streams opened before querying the capability', ('IRP', 'URB', 'device object')), 2050: ('USB3_BUGCODE_STREAMS_COUNT', 'invalid number of static streams', ('requested', 'granted', 'device object')), 2051: ('USB3_BUGCODE_STREAMS_ALREADY_OPEN', 'streams already open on the endpoint', ('IRP', 'URB', 'device object')), 2052: ('USB3_BUGCODE_HANDLE_LEAK', 'leaked USBD handle or URB', ('leaked handle context', 'device object', 'reserved')), 2053: ('USB3_BUGCODE_STREAMS_CLOSE_STATE', 'close-streams URB in an invalid state', ('WDFREQUEST', 'URB', 'device object')), 2054: ('USB3_BUGCODE_CHAINED_MDL_NOT_QUERIED', 'chained MDL before querying the capability', ('IRP', 'URB', 'device object')), 2055: ('USB3_BUGCODE_MDL_TOO_SMALL', 'transfer length exceeds the MDL byte count', ('IRP', 'URB', 'device object')), 4097: ('XHCI_HSE', 'controller asserted HSE (host system error)', None), 4098: ('XHCI_HCE', 'controller asserted HCE (host controller error)', None), 4099: ('XHCI_STOP_EP_UNHANDLED', 'stop-endpoint returned an unhandled completion code', None), 4100: ('XHCI_CONTEXT_STATE_ERROR', 'context state error after endpoint stop', None), 4103: ('XHCI_RESET_FAILED', 'controller reset failed during reset recovery', None), 4104: ('XHCI_RESTART_FAILED', 'controller restart failed during reset recovery', None), 4105: ('XHCI_COMMAND_TIMEOUT', 'a controller command failed to complete after the command-timeout abort', None), 4107: ('XHCI_STOP_FAILED', 'controller stop failed during reset recovery', None), 4109: ('XHCI_CONTROLLER_REMOVED', 'controller was physically removed', None), 4113: ('XHCI_EVENT_RING_FULL', 'the controller reported the event ring became full; events are known to be dropped', None), 4114: ('XHCI_COMMAND_OUT_OF_ORDER', 'command completed out of order', None), 4124: ('XHCI_D0ENTRY_FAILED', 'D0Entry for the xHCI controller failed', None), 12288: ('HUB_RESET_RECOVERED', 'misbehaving hub was reset successfully', None), 12289: ('HUB_RESET_FAILED', 'hub reset failed', None), 12290: ('HUB_SS_DISABLED', 'non-functional SuperSpeed hub disabled', None), 12291: ('HUB_DEVICE_ENUM_FAILED', 'a USB device failed enumeration', None)}
_XHCI_TRB_TYPE = {1: 'Normal', 2: 'Setup', 3: 'Data', 4: 'Status', 6: 'Link', 9: 'EnableSlot', 10: 'DisableSlot', 11: 'AddressDevice', 12: 'ConfigureEndpoint', 13: 'EvaluateContext', 14: 'ResetEndpoint', 15: 'StopEndpoint', 16: 'SetTRDequeue', 17: 'ResetDevice', 23: 'NoOpCommand', 32: 'TransferEvent', 33: 'CommandCompletionEvent', 34: 'PortStatusChangeEvent', 35: 'BandwidthRequestEvent', 36: 'DoorbellEvent', 37: 'HostControllerEvent', 38: 'DeviceNotificationEvent', 39: 'MFINDEXWrapEvent'}
_XHCI_COMPLETION = {0: 'Invalid', 1: 'Success', 2: 'DataBufferError', 3: 'BabbleDetected', 4: 'USBTransactionError', 5: 'TRBError', 6: 'StallError', 7: 'ResourceError', 8: 'BandwidthError', 9: 'NoSlotsAvailable', 10: 'InvalidStreamType', 11: 'SlotNotEnabled', 12: 'EndpointNotEnabled', 13: 'ShortPacket', 14: 'RingUnderrun', 15: 'RingOverrun', 16: 'VFEventRingFull', 17: 'ParameterError', 18: 'BandwidthOverrun', 19: 'ContextStateError', 20: 'NoPingResponse', 21: 'EventRingFull', 22: 'IncompatibleDevice', 23: 'MissedServiceError', 24: 'CommandRingStopped', 25: 'CommandAborted', 26: 'Stopped', 27: 'StoppedLengthInvalid', 28: 'StoppedShortPacket', 29: 'MaxExitLatencyTooLarge', 31: 'IsochBufferOverrun', 32: 'EventLostError', 33: 'UndefinedError', 34: 'InvalidStreamID', 35: 'SecondaryBandwidthError', 36: 'SplitTransactionError'}
_USBSTS_BITS = ((0, 'HCH'), (2, 'HSE'), (3, 'EINT'), (4, 'PCD'), (8, 'SSS'), (9, 'RSS'), (10, 'SRE'), (11, 'CNR'), (12, 'HCE'))
_USBCMD_BITS = ((0, 'R/S'), (1, 'HCRST'), (2, 'INTE'), (3, 'HSEE'), (7, 'LHCRST'), (8, 'CSS'), (9, 'CRS'), (10, 'EWE'), (11, 'EU3S'))
_PORTSC_BITS = ((0, 'CCS'), (1, 'PED'), (3, 'OCA'), (4, 'PR'), (9, 'PP'), (16, 'LWS'), (17, 'CSC'), (18, 'PEC'), (19, 'WRC'), (20, 'OCC'), (21, 'PRC'), (22, 'PLC'), (23, 'CEC'), (24, 'CAS'), (25, 'WCE'), (26, 'WDE'), (27, 'WOE'), (30, 'DR'), (31, 'WPR'))
_DWC3_GCTL = 49424
_DWC3_GSTS = 49432
_DWC3_GSNPSID = 49440
_DWC3_GBUSERRADDRLO = 49456
_DWC3_GBUSERRADDRHI = 49460
_DWC3_GHWPARAMS0 = 49472
_AIC2_MASK_SET_OFFSET = 25600
_AIC2_HW_STATE_OFFSET = 26624

def _phys32(address):
    try:
        return int(p.read32(address))
    except Exception:
        return None

def _phys64(address):
    try:
        return int(p.read64(address))
    except Exception:
        return None

def _decode_bits(value, table):
    if value is None:
        return '?'
    names = [name for bit, name in table if value & 1 << bit]
    return '|'.join(names) if names else '-'

def _describe_device_object(pointer):
    """Name a DEVICE_OBJECT that no longer has a devnode.

    ``0x144 (0x2, ...)`` reports the PDO of a device that has *already failed*
    re-enumeration, so by the time the guest is held the devnode is routinely
    gone and the devnode walk finds nothing -- which is exactly what happened
    on the 2026-07-30 capture.  The object itself normally outlives the
    devnode, because the hub still holds a reference on it while it bugchecks.

    _DEVICE_OBJECT: Type 0x00 (== IO_TYPE_DEVICE, 3), Size 0x02,
    ReferenceCount 0x04, DriverObject 0x08, NextDevice 0x10, AttachedDevice
    0x18, Flags 0x30, DeviceExtension 0x40, DeviceType 0x48, StackSize 0x4c.
    _DRIVER_OBJECT: Type 0x00 (== IO_TYPE_DRIVER, 4), DriverStart 0x18,
    DriverSize 0x20, DriverName 0x38 (UNICODE_STRING).  Both Type fields are
    checked, so a stale or reused allocation is reported as unusable rather
    than decoded into a confident lie.
    """
    if not _is_kernel_pointer(pointer):
        return None
    device_type = _u16(pointer)
    result = {'object': pointer, 'io_type': device_type}
    if device_type != 3:
        result['usable'] = False
        result['note'] = 'not an IO_TYPE_DEVICE object; the allocation has been freed or reused, so nothing can be recovered from it'
        return result
    result['usable'] = True
    result['reference_count'] = _u32(pointer + 4)
    result['flags'] = _u32(pointer + 48)
    result['device_type'] = _u32(pointer + 72)
    result['stack_size'] = _u32(pointer + 76)
    driver = _u64(pointer + 8)
    result['driver_object'] = driver
    if _is_kernel_pointer(driver) and _u16(driver) == 4:
        result['driver_name'] = _unicode_string(driver + 56)
    return result
_XHCI_HCSPARAMS2_OFFSET = 8
_DRAM_BASE_FALLBACK = 1099511627776
_XHCI_DCBAA_DEPTH = 8
_XHCI_SCRATCHPAD_DEPTH = 8

def _aic2_base():
    """Return the AIC controller base from the live ADT, or None."""
    for path in ('/arm-io/aic', '/arm-io/aic2'):
        try:
            node = hv.adt[path]
        except Exception:
            continue
        try:
            return int(node.get_reg(0)[0])
        except Exception:
            continue
    return None

def _aic_line_state(lines, base=None):
    """Read MASK_SET and HW_STATE for selected physical AIC lines."""
    base = base if base is not None else _aic2_base()
    result = {'base': base, 'lines': {}}
    if base is None:
        result['error'] = 'AIC base not resolvable from the ADT'
        return result
    for line in lines:
        word = (line >> 5) * 4
        bit = 1 << (line & 31)
        mask = _phys32(base + _AIC2_MASK_SET_OFFSET + word)
        hardware = _phys32(base + _AIC2_HW_STATE_OFFSET + word)
        result['lines'][line] = {'masked': None if mask is None else bool(mask & bit), 'asserted': None if hardware is None else bool(hardware & bit), 'mask_word': mask, 'hw_word': hardware}
    return result
# J414s/T602x, kept ONLY as the fallback when the ADT cannot be read.
#
# These were the unconditional values, which made this probe silently wrong on
# every other machine: on J813/T8142 the real apertures are ASC 0x481600000 and
# SART 0x485C50000, so both reads landed on addresses this SoC does not have.
# A guarded read of a nonexistent address faults, and the verdict below reads a
# fault as "ANS was not a live DMA master" -- i.e. the wrong-SoC case produced a
# confident, wrong, plausible answer rather than an error.
#
# Resolve from the live ADT instead (_ans_apertures); the node's own reg tuple
# is correct on every target by construction.
_ANS_ASC_BASE_T602X = 14080278528
_ANS_SART_BASE_T602X = 14156103680
_ANS_ASC_CPU_CONTROL = 68
_ANS_ASC_CPU_CONTROL_START = 16
_ANS_SART_ENTRIES = 16
_ANS_SART_CONFIG_OFFSET = 0
_ANS_SART_PADDR_OFFSET = 64
_ANS_SART_SIZE_OFFSET = 128
_ANS_SART_PAGE_SHIFT = 12

def _guarded_read32(address):
    """Read one MMIO word with the proxy's exception guard armed.

    Returns (value, error).  ``value`` is None whenever the access faulted.

    GUARD.SKIP makes the proxy skip the faulting load instead of dying in its
    own exception handler; GUARD.SILENT stops it printing a register dump per
    access.  A skipped load leaves the destination register unchanged, so the
    returned word is meaningless -- the ONLY valid way to interpret a guarded
    read is to check get_exc_count().  Both set_exc_guard() and get_exc_count()
    reset that counter to zero (m1n1 src/proxy.c, P_SET_EXC_GUARD /
    P_GET_EXC_COUNT), so each call below starts from a clean count.
    """
    try:
        p.set_exc_guard(GUARD.SKIP | GUARD.SILENT)
    except Exception as error:
        return (None, 'proxy has no exception guard (%r)' % (error,))
    try:
        value = int(p.read32(address))
        faults = int(p.get_exc_count())
    except Exception as error:
        return (None, 'proxy read failed (%r)' % (error,))
    finally:
        try:
            p.set_exc_guard(GUARD.OFF)
        except Exception:
            pass
    if faults:
        return (None, 'faulted (%d exception(s)) -- domain off or unmapped' % faults)
    return (value, None)

def _ans_apertures():
    """(asc_base, sart_base, source) for THIS machine, from the live ADT.

    The reg tuples on /arm-io/ans and /arm-io/sart-ans are correct on every
    target by construction, and get_reg() applies the parent `ranges`
    translation -- so this needs no per-SoC table and cannot drift.  Measured:
    J414s/T602x gives 0x347400000 / 0x34BC50000, J813/T8142 gives 0x481600000 /
    0x485C50000.

    Falls back to the T602x constants only if the ADT is unreachable, and says
    so, because a probe that quietly reads another machine's addresses is worse
    than one that admits it is guessing.
    """
    try:
        asc = int(u.adt['/arm-io/ans'].get_reg(0)[0])
    except Exception:
        return (_ANS_ASC_BASE_T602X, _ANS_SART_BASE_T602X, 'T602x fallback (ADT unreachable)')
    sart = None
    for path in ('/arm-io/sart-ans', '/arm-io/sart'):
        try:
            sart = int(u.adt[path].get_reg(0)[0])
            break
        except Exception:
            continue
    if sart is None:
        return (asc, _ANS_SART_BASE_T602X, 'ans from ADT, sart from T602x fallback')
    return (asc, sart, 'live ADT')

def _ans_liveness():
    """Is the ANS coprocessor running, and what is still armed in its SART?

    ORDERED SO ONE FAULT ENDS THE PROBE.  The ASC CPU_CONTROL word is read
    first, alone.  If that faults, the ANS power domain is not answering and
    the SART block is not touched at all -- there is no information in 48 more
    faulting reads, only risk.
    """
    asc_base, sart_base, aperture_source = _ans_apertures()
    state = {'asc_base': asc_base, 'sart_base': sart_base, 'aperture_source': aperture_source, 'cpu_control': None, 'running': None, 'error': None, 'sart': [], 'sart_error': None, 'verdicts': []}
    value, error = _guarded_read32(asc_base + _ANS_ASC_CPU_CONTROL)
    if error is not None:
        state['error'] = error
        state['verdicts'].append('ANS ASC CPU_CONTROL @%#x did not answer (%s).  Either this profile never carried ANS, or the block is powered down / held in reset.  Either way ANS was not a live DMA master at the moment of the bugcheck.  (aperture source: %s)' % (asc_base + _ANS_ASC_CPU_CONTROL, error, aperture_source))
        return state
    state['cpu_control'] = value
    state['running'] = bool(value & _ANS_ASC_CPU_CONTROL_START)
    if state['running']:
        state['verdicts'].append('ANS ASC CPU_CONTROL=%#010x has START set: the coprocessor was STILL RUNNING when Windows died.  It is a live DMA master in memory the OS believes it owns.' % value)
    else:
        state['verdicts'].append("ANS ASC CPU_CONTROL=%#010x has START clear: the coprocessor's CPU was halted.  Note this says nothing about whether its fabric interface was quiesced -- only a PMGR reset does that." % value)
    try:
        p.set_exc_guard(GUARD.SKIP | GUARD.SILENT)
    except Exception as error:
        state['sart_error'] = 'proxy has no exception guard (%r)' % (error,)
        return state
    raw = []
    try:
        for index in range(_ANS_SART_ENTRIES):
            raw.append((int(p.read32(sart_base + _ANS_SART_CONFIG_OFFSET + 4 * index)), int(p.read32(sart_base + _ANS_SART_PADDR_OFFSET + 4 * index)), int(p.read32(sart_base + _ANS_SART_SIZE_OFFSET + 4 * index))))
        faults = int(p.get_exc_count())
    except Exception as error:
        state['sart_error'] = 'proxy read failed (%r)' % (error,)
        return state
    finally:
        try:
            p.set_exc_guard(GUARD.OFF)
        except Exception:
            pass
    if faults:
        state['sart_error'] = 'SART @%#x did not answer (%d exception(s)); values discarded' % (sart_base, faults)
        return state
    armed = 0
    for index, (config, paddr, size) in enumerate(raw):
        flags = config & 255
        entry = {'entry': index, 'flags': flags, 'paddr': paddr << _ANS_SART_PAGE_SHIFT, 'size': size << _ANS_SART_PAGE_SHIFT, 'armed': flags != 0}
        if entry['armed']:
            armed += 1
        state['sart'].append(entry)
    state['sart_armed'] = armed
    if armed:
        state['verdicts'].append('%d of %d SART entries are still ARMED.  SART is an ALLOW list: an armed entry PERMITS ANS DMA into that range.  If any of these cover memory Windows has reclaimed, they are a loaded gun.' % (armed, _ANS_SART_ENTRIES))
    else:
        state['verdicts'].append('No SART entry is armed; ANS cannot DMA anywhere.')
    return state
_DART_T8110_PROTECT = 512
_DART_T8110_PROTECT_TTBR_TCR = 1
_DART_T8110_PARAMS4 = 12
_DART_T8110_PARAMS4_NSID_MASK = 511
_DART_T8110_TCR_OFF = 4096
_DART_T8110_TTBR_OFF = 5120
_DART_T8110_TCR_TRANSLATE_ENABLE = 1
_DART_T8110_TCR_BYPASS_DART = 2
_DART_T8110_TCR_BYPASS_DAPF = 4
_DART_T8110_TTBR_VALID = 1
_DART_T8110_TTBR_SHIFT = 14
_DART_SID_DEPTH = 8
_USB_DART_PATHS = ('/arm-io/dart-usb0', '/arm-io/dart-usb1', '/arm-io/dart-usb2')

def _decode_dart_tcr(tcr, ttbr):
    """Name the stream state a TCR/TTBR pair puts a DMA master in."""
    if tcr is None:
        return 'unreadable'
    translate = bool(tcr & _DART_T8110_TCR_TRANSLATE_ENABLE)
    bypass = bool(tcr & (_DART_T8110_TCR_BYPASS_DART | _DART_T8110_TCR_BYPASS_DAPF))
    if tcr == 0:
        return 'BLOCKED (neither translate nor bypass -- every DMA aborts)'
    if translate:
        if not ttbr:
            return 'TRANSLATE with TTBR=0 (table walk to physical address ZERO)'
        if not ttbr & _DART_T8110_TTBR_VALID:
            return 'TRANSLATE with TTBR invalid'
        return 'translate (TTBR L1 @ %#x)' % (ttbr >> 2 << _DART_T8110_TTBR_SHIFT)
    if bypass:
        return 'bypass'
    return 'unknown TCR %#x' % tcr

def _usb_dart_state():
    """Read every USB DART's per-stream TCR/TTBR without disturbing them.

    Every access is guarded: these blocks may be powered down, and an
    unguarded abort inside the proxy ends the run.
    """
    result = {'darts': [], 'verdicts': [], 'error': None}
    bases = []
    for path in _USB_DART_PATHS:
        try:
            node = hv.adt[path]
        except Exception:
            continue
        for instance in range(4):
            try:
                base = int(node.get_reg(instance)[0])
            except Exception:
                break
            bases.append((path, instance, base))
    if not bases:
        result['error'] = 'no /arm-io/dart-usb* node resolved from the ADT (m1n1 strips the node backing its own console port, but not all of them)'
        return result
    for path, instance, base in bases:
        entry = {'path': path, 'instance': instance, 'base': base, 'protect': None, 'locked': None, 'nsid': None, 'streams': [], 'error': None}
        protect, error = _guarded_read32(base + _DART_T8110_PROTECT)
        if error is not None:
            entry['error'] = error
            result['darts'].append(entry)
            continue
        entry['protect'] = protect
        entry['locked'] = bool(protect & _DART_T8110_PROTECT_TTBR_TCR)
        try:
            p.set_exc_guard(GUARD.SKIP | GUARD.SILENT)
        except Exception as exc:
            entry['error'] = 'proxy has no exception guard (%r)' % (exc,)
            result['darts'].append(entry)
            continue
        raw = []
        try:
            params4 = int(p.read32(base + _DART_T8110_PARAMS4))
            for sid in range(_DART_SID_DEPTH):
                raw.append((int(p.read32(base + _DART_T8110_TCR_OFF + 4 * sid)), int(p.read32(base + _DART_T8110_TTBR_OFF + 4 * sid))))
            faults = int(p.get_exc_count())
        except Exception as exc:
            entry['error'] = 'proxy read failed (%r)' % (exc,)
            result['darts'].append(entry)
            continue
        finally:
            try:
                p.set_exc_guard(GUARD.OFF)
            except Exception:
                pass
        if faults:
            entry['error'] = '%d exception(s) during the sweep; values discarded' % faults
            result['darts'].append(entry)
            continue
        entry['nsid'] = params4 & _DART_T8110_PARAMS4_NSID_MASK
        for sid, (tcr, ttbr) in enumerate(raw):
            entry['streams'].append({'sid': sid, 'tcr': tcr, 'ttbr': ttbr, 'state': _decode_dart_tcr(tcr, ttbr)})
        result['darts'].append(entry)
    blocked = []
    walking_null = []
    for entry in result['darts']:
        for stream in entry['streams']:
            if stream['state'].startswith('BLOCKED'):
                blocked.append((entry, stream))
            elif 'physical address ZERO' in stream['state']:
                walking_null.append((entry, stream))
    if walking_null:
        result['verdicts'].append('%d USB DART stream(s) have TRANSLATE enabled with TTBR = 0.  Any DMA from those masters makes the DART fetch a translation table from PHYSICAL ADDRESS ZERO, a terabyte below the first byte of DRAM.  That is a read from address 0 -- the same address DWC3 latched in GBUSERRADDR.' % len(walking_null))
    if blocked:
        result['verdicts'].append('%d USB DART stream(s) have TCR = 0: neither translating nor bypassing, so every DMA from those masters is rejected at the DART.  This is the state AppleDartIoMmuDxe leaves a DART in when its PARAMS2 bypass-support probe reads back clear.' % len(blocked))
    if not result['verdicts'] and result['darts']:
        result['verdicts'].append('Every readable USB DART stream is still in bypass at the moment of the stop, which is what 271 boots of DXE-init logging already predicted.  xHCI DMA was untranslated, nothing stranded it between ExitBootServices and the bugcheck, and the DART hypothesis is dead in both its forms.')
    return result

def win_usb_darts(save=False, label='usb-darts'):
    """Print the USB DART bypass/translate/blocked state for every stream."""
    state = _usb_dart_state()
    print('=== USB DART STATE ===')
    if state.get('error'):
        print('  %s' % state['error'])
    for entry in state['darts']:
        print('  %s[%d] @ %#x' % (entry['path'], entry['instance'], entry['base']))
        if entry.get('error'):
            print('      %s' % entry['error'])
            continue
        print('      PROTECT     : %#010x locked=%s nsid=%s' % (entry['protect'], entry['locked'], entry['nsid']))
        for stream in entry['streams']:
            print('      SID %-3d     : TCR=%#010x TTBR=%#010x  %s' % (stream['sid'], stream['tcr'], stream['ttbr'], stream['state']))
    for line in state['verdicts']:
        print('  -> %s' % line)
    if save:
        _OUT.mkdir(parents=True, exist_ok=True)
        safe_label = re.sub('[^A-Za-z0-9_.-]+', '-', label).strip('-') or 'darts'
        stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        path = _OUT / f'{stamp}-{safe_label}.json'
        path.write_text(json.dumps(state, indent=2, default=str) + '\n')
        print('  saved           : %s' % path)
        state['path'] = str(path)
    return state

def win_ans_liveness(save=False, label='ans-liveness'):
    """Standalone ANS liveness + SART inventory, printed and optionally saved."""
    state = _ans_liveness()
    print('=== ANS LIVENESS ===')
    # Print WHICH apertures were probed, always.  These used to be J414s
    # constants on every target; seeing the addresses is what makes a
    # wrong-machine reading obvious instead of convincing.
    print('  apertures       : ASC %#x SART %#x (%s)' % (
        state['asc_base'], state['sart_base'], state.get('aperture_source', 'unknown')))
    if state.get('error'):
        print('  ASC @%#x       : %s' % (state['asc_base'], state['error']))
    else:
        print('  ASC CPU_CONTROL : %#010x START=%d' % (state['cpu_control'], int(bool(state['running']))))
    if state.get('sart_error'):
        print('  SART @%#x      : %s' % (state['sart_base'], state['sart_error']))
    else:
        for entry in state['sart']:
            if not entry['armed']:
                continue
            print('      SART[%02d]    : flags=%#04x paddr=%#x size=%#x' % (entry['entry'], entry['flags'], entry['paddr'], entry['size']))
        print('      armed       : %d of %d' % (state.get('sart_armed', 0), _ANS_SART_ENTRIES))
    for line in state['verdicts']:
        print('  -> %s' % line)
    if save:
        _OUT.mkdir(parents=True, exist_ok=True)
        safe_label = re.sub('[^A-Za-z0-9_.-]+', '-', label).strip('-') or 'ans'
        stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        path = _OUT / f'{stamp}-{safe_label}.json'
        path.write_text(json.dumps(state, indent=2, default=str) + '\n')
        print('  saved           : %s' % path)
        state['path'] = str(path)
    return state
_WLAN_DART_BASE = 23957864448
_WLAN_DART_LENGTH = 16384
_WLAN_RESERVATION_SIZE = 65536
_WLAN_PAGE_BYTES = 16384
_WLAN_L1_OFFSET = 0
_WLAN_MSI_L2_OFFSET = 16384
_WLAN_CLIENT_L2_OFFSET = 32768
_WLAN_DESCRIPTOR_OFFSET = 49152
_WLAN_DESCRIPTOR_SIZE = 96
_WLAN_SIGNATURE = 843601742
_WLAN_MSI_L1_INDEX = 127
_WLAN_MSI_L2_INDEX = 2047
_WLAN_MSI_PAGE_BASE = 4294950912
_WLAN_CLIENT_L1_INDEX = 16
_WLAN_PTE_OFFSET_MASK = (1 << 40) - 1 & ~((1 << 10) - 1)
_WLAN_PTE_FLAGS = 4095 << 40 | 1

def _wlan_encode_pte(physical):
    """ntasi_dart_pte_encode(&ntasi_dart_params_t8110, physical, 0, ...)."""
    field = physical >> 14 << 10 & _WLAN_PTE_OFFSET_MASK
    if field >> 10 != physical >> 14:
        return None
    return field | _WLAN_PTE_FLAGS

def _wlan_encode_ttbr(l1_physical):
    """ntasi_dart_t8110_domain_encode_ttbr(), same bits m1n1 writes."""
    if l1_physical & _WLAN_PAGE_BYTES - 1:
        return None
    return l1_physical >> 14 << 2 & 1073741820 | 1

def _wlan_check_descriptor(raw, base, dart_base):
    """ntasi_dart_wireless_handoff_validate(), check for check, in order.

    Returns (status_name, detail) with status_name None when every check the
    driver runs would pass.  The names are the NTASI_DART_WIRELESS_HANDOFF_ERR_*
    enumerators, so the answer maps one-to-one onto
    WirelessHandoffStatusText() in AppleDart.c.
    """
    body = raw[_WLAN_DESCRIPTOR_OFFSET:_WLAN_DESCRIPTOR_OFFSET + _WLAN_DESCRIPTOR_SIZE]
    fields = struct.unpack_from('<IHHIHHQQQQQQQQIIII', body, 0)
    signature, version, structure_size, flags, sid, page_shift, reservation_base, reservation_size, guest_memory_top, physical_memory_top, descriptor_dart_base, l1_physical, msi_l2_physical, descriptor_physical, l1_crc32, msi_l2_crc32, descriptor_crc32, reserved = fields
    decoded = {'signature': signature, 'version': version, 'structure_size': structure_size, 'flags': flags, 'sid': sid, 'page_shift': page_shift, 'reservation_base': reservation_base, 'reservation_size': reservation_size, 'guest_memory_top': guest_memory_top, 'physical_memory_top': physical_memory_top, 'dart_base': descriptor_dart_base, 'l1_physical': l1_physical, 'msi_l2_physical': msi_l2_physical, 'descriptor_physical': descriptor_physical, 'l1_crc32': l1_crc32, 'msi_l2_crc32': msi_l2_crc32, 'descriptor_crc32': descriptor_crc32, 'reserved': reserved}
    ordered = [('ERR_SIGNATURE', signature == _WLAN_SIGNATURE, f'signature={signature:#010x} want={_WLAN_SIGNATURE:#010x}'), ('ERR_VERSION', version == 2, f'version={version}'), ('ERR_STRUCT_SIZE', structure_size == _WLAN_DESCRIPTOR_SIZE, f'structure_size={structure_size}'), ('ERR_FLAGS', flags == 1, f'flags={flags:#x}'), ('ERR_SID', sid == 1, f'sid={sid}'), ('ERR_PAGE_SHIFT', page_shift == 14, f'page_shift={page_shift}'), ('ERR_RESERVED_FIELD', reserved == 0, f'reserved={reserved:#x}'), ('ERR_RESERVATION_BASE', reservation_base == base, f'descriptor={reservation_base:#x} mapped={base:#x}'), ('ERR_RESERVATION_SIZE', reservation_size == _WLAN_RESERVATION_SIZE, f'reservation_size={reservation_size:#x}'), ('ERR_PHYSICAL_TOP', physical_memory_top >= base + _WLAN_RESERVATION_SIZE, f'physical_memory_top={physical_memory_top:#x}'), ('ERR_L1_PHYSICAL', l1_physical == base + _WLAN_L1_OFFSET, f'l1_physical={l1_physical:#x}'), ('ERR_MSI_L2_PHYSICAL', msi_l2_physical == base + _WLAN_MSI_L2_OFFSET, f'msi_l2_physical={msi_l2_physical:#x}'), ('ERR_DESCRIPTOR_PHYSICAL', descriptor_physical == base + _WLAN_DESCRIPTOR_OFFSET, f'descriptor_physical={descriptor_physical:#x}'), ('ERR_DART_BASE', descriptor_dart_base == dart_base, f'descriptor={descriptor_dart_base:#x} mapped={dart_base:#x}')]
    for name, ok, detail in ordered:
        if not ok:
            return (name, detail, decoded)
    zeroed = bytearray(body)
    zeroed[88:92] = b'\x00\x00\x00\x00'
    computed = zlib.crc32(bytes(zeroed)) & 4294967295
    if descriptor_crc32 == 0 or computed != descriptor_crc32:
        return ('ERR_DESCRIPTOR_CRC', f'stored={descriptor_crc32:#010x} computed={computed:#010x}', decoded)
    computed = zlib.crc32(raw[_WLAN_L1_OFFSET:_WLAN_L1_OFFSET + _WLAN_PAGE_BYTES]) & 4294967295
    if computed != l1_crc32:
        return ('ERR_L1_CRC', f'stored={l1_crc32:#010x} computed={computed:#010x}', decoded)
    computed = zlib.crc32(raw[_WLAN_MSI_L2_OFFSET:_WLAN_MSI_L2_OFFSET + _WLAN_PAGE_BYTES]) & 4294967295
    if computed != msi_l2_crc32:
        return ('ERR_MSI_L2_CRC', f'stored={msi_l2_crc32:#010x} computed={computed:#010x}', decoded)
    return (None, 'ok', decoded)

def _wlan_check_deny_all(raw, base):
    """ntasi_dart_runtime_validate_inherited_deny_all() over the first 3 pages.

    The only nonzero entries permitted are L1[127] -> the MSI L2 page and
    MSI_L2[2047] -> physical 0xffffc000.  The third page (the Windows-owned
    client L2) must still be entirely zero.
    """
    entries_per_page = _WLAN_PAGE_BYTES // 8
    words = struct.unpack_from('<%dQ' % (entries_per_page * 3), raw, 0)
    expected_l1 = _wlan_encode_pte(base + _WLAN_PAGE_BYTES)
    expected_leaf = _wlan_encode_pte(_WLAN_MSI_PAGE_BASE)
    divergent = []
    for index, value in enumerate(words):
        expected = 0
        if index == _WLAN_MSI_L1_INDEX:
            expected = expected_l1
        elif index == entries_per_page + _WLAN_MSI_L2_INDEX:
            expected = expected_leaf
        if value != expected:
            page = ('L1', 'MSI_L2', 'CLIENT_L2')[index // entries_per_page]
            divergent.append(f'{page}[{index % entries_per_page}]={value:#x} want={expected:#x}')
            if len(divergent) >= 8:
                divergent.append('... (truncated)')
                break
    return divergent

def win_wireless_dart(save=True, label='wireless-dart'):
    """Replay AppleDart.sys's start-time admission rules against live silicon.

    Read-only.  Run this at a hypervisor hold with Windows up, when
    ACPI\\NTAS0011 is at problem=10 / 0xC0000182 and you need to know WHICH of
    the driver's checks refused.  It prints the first failing rule by name and
    the AppleDart.c line that returns on it.

    It also reports whether the provider ever armed: L1[16] is written only by
    AppleDartClientServerStart() and cleared only by its Stop(), so a nonzero
    L1[16] means PrepareHardware got all the way through at least once.
    """
    report = {'read_only': True, 'captured_utc': _datetime.datetime.now(_datetime.timezone.utc).isoformat()}
    verdicts = []
    print('=== WIRELESS DART (AppleDart.sys admission replay) ===')
    try:
        reservation = _derive_wireless_reservation()
    except Exception as exc:
        print('  reservation      : UNDERIVABLE (%s)' % exc)
        report['error'] = str(exc)
        return report
    base = int(reservation['base'])
    report['reservation'] = {k: int(v) for k, v in reservation.items()}
    print('  reservation      : %#x + %#x' % (base, _WLAN_RESERVATION_SIZE))

    def read32(address):
        return int(p.read32(address)) & 4294967295
    registers = {name: read32(_WLAN_DART_BASE + offset) for name, offset in (('params1', 0), ('params2', 4), ('params3', 8), ('params4', 12), ('tlb_command', 128), ('error', 256), ('error_streams', 448), ('protect', 512), ('sid1_tcr', 4100), ('sid1_ttbr', 5124))}
    report['dart_registers'] = registers
    log2_page_size = registers['params1'] >> 24 & 15
    pa_width = registers['params3'] >> 24 & 63
    sid_count = registers['params4'] & 511
    expected_ttbr = _wlan_encode_ttbr(base)
    print('  DART %#x   : TCR_SID1=%#010x TTBR_SID1=%#010x (want %#010x)' % (_WLAN_DART_BASE, registers['sid1_tcr'], registers['sid1_ttbr'], expected_ttbr if expected_ttbr is not None else 0))
    print('                     PROTECT=%#010x TLB_CMD=%#010x log2_page=%d pa_width=%d sid_count=%d' % (registers['protect'], registers['tlb_command'], log2_page_size, pa_width, sid_count))
    domain_failure = None
    if log2_page_size != 14 or pa_width < 14 or pa_width > 63 or (sid_count <= 1):
        domain_failure = ('ERR_PARAMS', f'log2_page={log2_page_size} pa_width={pa_width} sid_count={sid_count}')
    elif registers['protect'] & 1:
        domain_failure = ('ERR_PROTECTED', f"PROTECT={registers['protect']:#x}")
    elif registers['tlb_command'] & 2147483648:
        domain_failure = ('ERR_BUSY', f"TLB_CMD={registers['tlb_command']:#x}")
    elif base >> pa_width != 0:
        domain_failure = ('ERR_RANGE', f'l1={base:#x} pa_width={pa_width}')
    elif registers['sid1_tcr'] != 1 or registers['sid1_ttbr'] != expected_ttbr:
        domain_failure = ('ERR_READBACK', f"TCR={registers['sid1_tcr']:#x} TTBR={registers['sid1_ttbr']:#x} want TCR=0x1 TTBR={expected_ttbr:#x}")
    report['domain_failure'] = domain_failure
    try:
        raw = bytes(p.iface.readmem(base, _WLAN_RESERVATION_SIZE))
    except Exception as exc:
        print('  carveout         : UNREADABLE (%s)' % exc)
        report['error'] = f'carveout unreadable: {exc}'
        return report
    if len(raw) != _WLAN_RESERVATION_SIZE:
        print('  carveout         : SHORT READ (%d bytes)' % len(raw))
        report['error'] = f'short carveout read: {len(raw)}'
        return report
    handoff_status, handoff_detail, decoded = _wlan_check_descriptor(raw, base, _WLAN_DART_BASE)
    report['handoff_failure'] = handoff_status
    report['handoff_detail'] = handoff_detail
    report['descriptor'] = decoded
    deny_all = _wlan_check_deny_all(raw, base)
    report['deny_all_divergence'] = deny_all
    l1 = struct.unpack_from('<%dQ' % (_WLAN_PAGE_BYTES // 8), raw, 0)
    client_l1 = l1[_WLAN_CLIENT_L1_INDEX]
    client_l2 = raw[_WLAN_CLIENT_L2_OFFSET:_WLAN_CLIENT_L2_OFFSET + _WLAN_PAGE_BYTES]
    client_l2_live = sum((1 for value in struct.unpack('<%dQ' % (_WLAN_PAGE_BYTES // 8), client_l2) if value != 0))
    report['client_l1_entry'] = client_l1
    report['client_l2_live_entries'] = client_l2_live
    print('  descriptor       : %s (%s)' % ('OK' if handoff_status is None else handoff_status, handoff_detail))
    print('  deny-all layout  : %s' % ('OK' if not deny_all else '; '.join(deny_all)))
    print('  L1[%d] (client)   : %#x    client L2 live entries: %d' % (_WLAN_CLIENT_L1_INDEX, client_l1, client_l2_live))
    if handoff_status is not None:
        verdicts.append(f'AppleDart.c:1071 would return STATUS_DEVICE_CONFIGURATION_ERROR: wireless handoff ABI v2 descriptor rejected ({handoff_status}, {handoff_detail})')
    if deny_all or domain_failure is not None:
        verdicts.append(f"AppleDart.c:1108 would return STATUS_DEVICE_CONFIGURATION_ERROR: inherited SID-1 validation failed (domain={(domain_failure[0] if domain_failure else 'OK')}, tables={('LAYOUT' if deny_all else 'OK')})")
    if client_l1 != 0:
        verdicts.append(f'AppleDartClientServer.c:733 would refuse to arm the provider: L1[{_WLAN_CLIENT_L1_INDEX}] is {client_l1:#x}, not zero. That entry is written ONLY by AppleDartClientServerStart(), so AppleDart.sys DID complete PrepareHardware at least once this boot and its ReleaseHardware did not restore the carveout')
    if client_l2_live:
        verdicts.append(f'AppleDartClientServer.c:722 would refuse to arm the provider: the client L2 page has {client_l2_live} live entries')
    if not verdicts:
        verdicts.append("every AppleDart.sys start-time rule passes against live silicon right now. If ACPI\\NTAS0011 is still at 0xC0000182 the refusal is upstream of the carveout: run win_msi_devnodes('NTAS0011') and compare the granted resource list against AppleDart.c:949 (no interrupt, at most one memory descriptor), then suspect the DRT0 method channel (AppleDart.c:733)")
    report['verdicts'] = verdicts
    for line in verdicts:
        print('  -> %s' % line)
    if save:
        _OUT.mkdir(parents=True, exist_ok=True)
        safe_label = re.sub('[^A-Za-z0-9_.-]+', '-', label).strip('-') or 'wdart'
        stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        path = _OUT / f'{stamp}-{safe_label}.json'
        path.write_text(json.dumps(report, indent=2, default=str) + '\n')
        path.chmod(384)
        print('  saved            : %s' % path)
        report['path'] = str(path)
    return report
_UNMOUNTABLE_STATUS = {3221225522: ('STATUS_DISK_CORRUPT_ERROR', 'the filesystem structures are corrupt -- an unclean dismount / dirty volume is the usual cause'), 3221225730: ('STATUS_FILE_CORRUPT_ERROR', 'a specific file/metadata record is corrupt'), 3221225807: ('STATUS_UNRECOGNIZED_VOLUME', 'NO filesystem driver claimed the volume -- the bytes on disk are not a filesystem NTFS recognises'), 3221225861: ('STATUS_IO_DEVICE_ERROR', 'the READ ITSELF FAILED -- this is a transport/DMA fault, not filesystem damage'), 3221225488: ('STATUS_INVALID_DEVICE_REQUEST', 'the device rejected the request the filesystem issued'), 3221225628: ('STATUS_DEVICE_DATA_ERROR', 'unrecoverable media/transfer data error'), 3221225493: ('STATUS_NONEXISTENT_SECTOR', 'a read went past the end of the reported medium -- geometry or capacity disagreement'), 3221225507: ('STATUS_BUFFER_TOO_SMALL', 'buffer too small'), 3221225524: ('STATUS_OBJECT_NAME_NOT_FOUND', 'the boot volume object could not be resolved by name'), 0: ('STATUS_SUCCESS', 'no status recorded -- the mount was not even attempted')}
_BUGCHECK_PARAMETERS = {1: ('APC_INDEX_MISMATCH', ('address', 'APC state index', 'call depth', 'reserved')), 10: ('IRQL_NOT_LESS_OR_EQUAL', ('referenced address', 'IRQL', '0=read 1=write 8=execute', 'instruction address')), 18: ('TRAP_CAUSE_UNKNOWN', ('trap/exception number', 'vector', 'reserved', 'reserved')), 80: ('PAGE_FAULT_IN_NONPAGED_AREA', ('referenced address', '0=read 1=write', 'instruction address', 'reserved')), 92: ('HAL_INITIALIZATION_FAILED', ('HAL phase/subcode', 'detail', 'detail', 'detail')), 123: ('INACCESSIBLE_BOOT_DEVICE', ('boot device object / UNICODE_STRING', 'NTSTATUS', 'reserved', 'reserved')), 126: ('SYSTEM_THREAD_EXCEPTION_NOT_HANDLED', ('exception code', 'exception address', 'exception record', 'context record')), 200: ('IRQL_UNEXPECTED_VALUE', ('subcode', 'detail', 'detail', 'detail')), 237: ('UNMOUNTABLE_BOOT_VOLUME', ('device object of the boot volume', 'NTSTATUS from the filesystem  <-- THE DISCRIMINATOR', 'reserved', 'reserved')), 239: ('CRITICAL_PROCESS_DIED', ('EPROCESS or ETHREAD that terminated', 'reserved', 'reserved', 'reserved')), 265: ('CRITICAL_STRUCTURE_CORRUPTION', ('reserved', 'reserved', 'reserved', 'corrupted-region type')), 324: ('BUGCODE_USB3_DRIVER', ('USB3 subcode (see win_usb3_forensics)', 'detail', 'detail', 'detail')), 458: ('SYNTHETIC_WATCHDOG_TIMEOUT', ('detail', 'detail', 'detail', 'detail'))}
_XHCI_IMOD_RESET_DEFAULT = 4000
_EDK2_ERST_NUMBER = 1
_XHC_DEVNODE_PATTERN = 'PNP0D15'
_MSI_ECAM_BASE = 23622320128
_MSI_ENDPOINTS = (('WIFI  BCM4388 14e4:4434', 1, 0, 0), ('BT    BCM4388 14e4:5f72', 1, 0, 1), ('SD    GL9755  17a0:9755', 2, 0, 0), ('RP0   Apple   106b:100c', 0, 0, 0), ('RP1   Apple   106b:100c', 0, 1, 0))
_MSI_AIC_FIRST = 1672
_MSI_AIC_LAST = 1704
_MSI_DOORBELL = 4294963200
_CM_RESOURCE_TYPE = {0: 'Null', 1: 'Port', 2: 'Interrupt', 3: 'Memory', 4: 'Dma', 5: 'DeviceSpecific', 6: 'BusNumber', 7: 'MemoryLarge', 128: 'NonArbitrated/Config', 129: 'DevicePrivate', 130: 'PcCardConfig', 131: 'MfCardConfig', 132: 'Connection'}
_CM_SHARE_DISPOSITION = {0: 'Undetermined', 1: 'DeviceExclusive', 2: 'DriverExclusive', 3: 'Shared'}
_CM_INTERRUPT_FLAGS = ((0, 'LATCHED'), (1, 'MESSAGE'), (2, 'POLICY_INCLUDED'), (4, 'SECONDARY_INTERRUPT'), (5, 'WAKE_HINT'))
_IO_RESOURCE_OPTION_BITS = ((1, 'PREFERRED'), (2, 'DEFAULT'), (8, 'ALTERNATIVE'))

def _io_resource_option(option):
    """Render IO_RESOURCE_DESCRIPTOR.Option, keeping any undefined bits visible."""
    if option == 0:
        return 'REQUIRED(0)'
    names = [name for bit, name in _IO_RESOURCE_OPTION_BITS if option & bit]
    unknown = option & ~11
    if unknown:
        names.append(f'?{unknown:#x}')
    return f"{'|'.join(names)}({option:#04x})"

def _msi_cfg_addr(bus, device, function, offset):
    return _MSI_ECAM_BASE + (bus << 20) + (device << 15) + (function << 12) + offset

def _msi_cfg32(bus, device, function, offset):
    return _phys32(_msi_cfg_addr(bus, device, function, offset))

def win_msi_config(endpoints=None):
    """Dump the PCI MSI / MSI-X capability of every endpoint that needs one.

    Reads ECAM physically, so it works whether or not Windows ever touched the
    device.  The single most important field is bit 0 of the MSI control word:
    if it is clear, Windows never enabled MSI, and no amount of AIC-side work
    matters yet.
    """
    endpoints = endpoints if endpoints is not None else _MSI_ENDPOINTS
    report = {}
    print(f'MSI config space (ECAM {_MSI_ECAM_BASE:#x})')
    for label, bus, device, function in endpoints:
        ident = _msi_cfg32(bus, device, function, 0)
        row = {'bus': bus, 'device': device, 'function': function, 'ident': ident, 'caps': {}}
        report[label] = row
        if ident is None or ident in (4294967295, 0):
            print(f'  {label} [{bus:02x}:{device:02x}.{function}] absent (ident={ident!r})')
            continue
        command = _msi_cfg32(bus, device, function, 4)
        status = command >> 16 & 65535 if command is not None else None
        row['command'] = None if command is None else command & 65535
        row['status'] = status
        print(f"  {label} [{bus:02x}:{device:02x}.{function}] id={ident:#010x} command={row['command']!r} status={status!r}")
        if command is not None:
            print(f'      COMMAND: IO={command & 1} MEM={command >> 1 & 1} BME={command >> 2 & 1} INTX_DISABLE={command >> 10 & 1}')
        if status is None or not status & 16:
            print('      no capability list')
            continue
        offset = _msi_cfg32(bus, device, function, 52)
        offset = None if offset is None else offset & 252
        visited = set()
        while offset and offset not in visited and (64 <= offset < 256):
            visited.add(offset)
            head = _msi_cfg32(bus, device, function, offset)
            if head is None or head == 4294967295:
                break
            cap_id = head & 255
            nxt = head >> 8 & 252
            if cap_id == 5:
                control = head >> 16 & 65535
                multi_capable = 1 << (control >> 1 & 7)
                multi_enabled = 1 << (control >> 4 & 7)
                addr_lo = _msi_cfg32(bus, device, function, offset + 4)
                sixty_four = bool(control & 128)
                if sixty_four:
                    addr_hi = _msi_cfg32(bus, device, function, offset + 8)
                    data = _msi_cfg32(bus, device, function, offset + 12)
                    data = None if data is None else data & 65535
                else:
                    addr_hi = 0
                    data = _msi_cfg32(bus, device, function, offset + 8)
                    data = None if data is None else data & 65535
                address = None
                if addr_lo is not None and addr_hi is not None:
                    address = addr_hi << 32 | addr_lo
                entry = {'offset': offset, 'control': control, 'enabled': bool(control & 1), 'messages_capable': multi_capable, 'messages_enabled': multi_enabled if control & 1 else 0, 'address': address, 'data': data, 'address64': sixty_four, 'per_vector_masking': bool(control & 256)}
                row['caps']['MSI'] = entry
                print(f"      MSI  @{offset:#04x} control={control:#06x} ENABLE={entry['enabled']} capable={multi_capable} enabled={entry['messages_enabled']} addr64={sixty_four} pvm={entry['per_vector_masking']}")
                print(f'           MessageAddress={(address if address is None else hex(address))} MessageData={(data if data is None else hex(data))}')
                if address is not None and address != 0:
                    expected = _MSI_DOORBELL
                    verdict = 'matches the Apple doorbell' if address == expected else f'DOES NOT match the expected doorbell {expected:#x}'
                    print(f'           -> {verdict}')
                if data is not None and address:
                    print(f'           -> implies AIC line {_MSI_AIC_FIRST} + {data} = {_MSI_AIC_FIRST + data} if data is a bank index, or {data} if absolute')
            elif cap_id == 17:
                control = head >> 16 & 65535
                table = _msi_cfg32(bus, device, function, offset + 4)
                pba = _msi_cfg32(bus, device, function, offset + 8)
                entry = {'offset': offset, 'control': control, 'enabled': bool(control & 32768), 'function_mask': bool(control & 16384), 'table_size': (control & 2047) + 1, 'table': table, 'pba': pba}
                row['caps']['MSIX'] = entry
                print(f"      MSIX @{offset:#04x} control={control:#06x} ENABLE={entry['enabled']} size={entry['table_size']} table={table!r} pba={pba!r}")
            offset = nxt
    return report

def _msi_decode_cm_resource_list(address, limit=64):
    """Decode a CM_RESOURCE_LIST at a guest virtual address."""
    if not _is_kernel_pointer(address):
        return None
    count = _u32(address)
    if count is None or count > 8:
        return None
    result = {'address': address, 'count': count, 'lists': []}
    cursor = address + 4
    for _ in range(count):
        interface_type = _u32(cursor)
        bus_number = _u32(cursor + 4)
        partial_count = _u32(cursor + 12)
        if partial_count is None or partial_count > limit:
            return result
        full = {'interface': interface_type, 'bus': bus_number, 'descriptors': []}
        base = cursor + 16
        for index in range(partial_count):
            raw = _read(base + index * 20, 20)
            if raw is None or len(raw) != 20:
                break
            kind, share, flags = struct.unpack_from('<BBH', raw, 0)
            item = {'type': kind, 'share': share, 'flags': flags, 'raw': raw.hex()}
            if kind == 2:
                if flags & 2:
                    group, message_count, vector, affinity = struct.unpack_from('<HHIQ', raw, 4)
                    item.update({'message': True, 'group': group, 'message_count': message_count, 'vector': vector, 'affinity': affinity})
                    level, tvector, taffinity = struct.unpack_from('<IIQ', raw, 4)
                    item['as_translated'] = {'level': level, 'vector': tvector, 'affinity': taffinity}
                else:
                    level, vector, affinity = struct.unpack_from('<IIQ', raw, 4)
                    item.update({'message': False, 'level': level, 'vector': vector, 'affinity': affinity})
            full['descriptors'].append(item)
        result['lists'].append(full)
        cursor = base + partial_count * 20
    return result

def _msi_decode_io_requirements(address, limit=64):
    """Decode an IO_RESOURCE_REQUIREMENTS_LIST at a guest virtual address."""
    if not _is_kernel_pointer(address):
        return None
    list_size = _u32(address)
    alternatives = _u32(address + 28)
    if alternatives is None or alternatives > 16:
        return None
    result = {'address': address, 'list_size': list_size, 'interface': _u32(address + 4), 'bus': _u32(address + 8), 'slot': _u32(address + 12), 'alternatives': alternatives, 'lists': []}
    cursor = address + 32
    for _ in range(alternatives):
        count = _u32(cursor + 4)
        if count is None or count > limit:
            return result
        entry = {'count': count, 'descriptors': []}
        base = cursor + 8
        for index in range(count):
            raw = _read(base + index * 32, 32)
            if raw is None or len(raw) != 32:
                break
            option, kind, share, _spare1, flags, _spare2 = struct.unpack_from('<BBBBHH', raw, 0)
            item = {'option': option, 'type': kind, 'share': share, 'flags': flags, 'raw': raw.hex()}
            if kind == 2:
                minimum, maximum, affinity_policy, group, priority, targeted = struct.unpack_from('<IIHHIQ', raw, 8)
                item.update({'message': bool(flags & 2), 'minimum_vector': minimum, 'maximum_vector': maximum, 'affinity_policy': affinity_policy, 'group': group, 'priority_policy': priority, 'targeted_processors': targeted})
            elif kind in (1, 3, 7):
                length, alignment, minimum, maximum = struct.unpack_from('<IIQQ', raw, 8)
                item.update({'length': length, 'alignment': alignment, 'minimum_address': minimum, 'maximum_address': maximum})
            elif kind == 6:
                minimum, maximum, length, _reserved = struct.unpack_from('<IIII', raw, 8)
                item.update({'minimum_bus': minimum, 'maximum_bus': maximum, 'length': length})
            entry['descriptors'].append(item)
        result['lists'].append(entry)
        cursor = base + count * 32
    return result

def _msi_print_resources(label, decoded):
    if decoded is None:
        print(f'    {label}: <none>')
        return
    if 'alternatives' in decoded:
        print(f"    {label}: {decoded['address']:#x} alternatives={decoded['alternatives']}")
        for index, entry in enumerate(decoded['lists']):
            print(f"      alt[{index}] count={entry['count']}")
            for item in entry['descriptors']:
                kind = item['type']
                option = _io_resource_option(item['option'])
                share = _CM_SHARE_DISPOSITION.get(item['share'], str(item['share']))
                head = f'        {_CM_RESOURCE_TYPE.get(kind, hex(kind)):<12} option={option} share={share}'
                if kind == 2:
                    names = _decode_bits(item['flags'], _CM_INTERRUPT_FLAGS)
                    targeted = item.get('targeted_processors')
                    targeted_text = '?' if targeted is None else f'{targeted:#x}'
                    print(f"{head} flags={item['flags']:#06x}({names}) vectors=[{item.get('minimum_vector')},{item.get('maximum_vector')}] policy={item.get('affinity_policy')} targeted={targeted_text}")
                elif kind in (1, 3, 7):
                    print(f"{head} flags={item['flags']:#06x} len={item.get('length'):#x} align={item.get('alignment'):#x} addr=[{item.get('minimum_address'):#x},{item.get('maximum_address'):#x}]")
                elif kind == 6:
                    print(f"{head} flags={item['flags']:#06x} bus=[{item.get('minimum_bus')},{item.get('maximum_bus')}] len={item.get('length')}")
                else:
                    print(f"{head} flags={item['flags']:#06x}")
                print(f"          raw={item['raw']}")
        return
    print(f"    {label}: {decoded['address']:#x} count={decoded['count']}")
    for full in decoded['lists']:
        for item in full['descriptors']:
            if item['type'] != 2:
                continue
            names = _decode_bits(item['flags'], _CM_INTERRUPT_FLAGS)
            if item.get('message'):
                print(f"      MESSAGE INTERRUPT flags={item['flags']:#06x}({names}) group={item['group']} count={item['message_count']} vector={item['vector']} affinity={item['affinity']:#x}")
                translated = item['as_translated']
                print(f"        translated-reading: level={translated['level']} vector={translated['vector']} affinity={translated['affinity']:#x}")
            else:
                print(f"      LINE INTERRUPT flags={item['flags']:#06x}({names}) level={item['level']} vector={item['vector']} affinity={item['affinity']:#x}")
            print(f"        raw={item['raw']}")

def win_msi_devnodes(pattern='VEN_14E4|VEN_17A0|PCI\\\\VEN|PNP0A08|PNP0A03'):
    """Decode the resources and requirements of the PCIe devnodes.

    This is the H3 test: if no alternative list contains an interrupt
    descriptor with the MESSAGE flag, Windows never asked for an MSI and the
    AIC side is irrelevant.  If one exists but the granted resource list is a
    LINE interrupt, the arbiter refused the message allocation instead.

    The default pattern deliberately includes the PCI root bridge (PNP0A08 /
    PNP0A03) as well as the endpoints.  Windows reports one generic
    STATUS_CONFLICTING_ADDRESSES for a whole devnode and never says which
    descriptor class failed, so the only way to exclude memory by arithmetic
    rather than by assumption is to read the bridge's GRANTED windows in the
    same capture as the endpoints' demands.  PCI0 and both root ports are at
    problem=0, so their granted CM_RESOURCE_LISTs are populated and directly
    comparable against the failing devices' length/alignment requirements.
    """
    kernel_base, _ = _kernel_base()
    root_rva = _get_symbols().exact('IopRootDeviceNode')
    if root_rva is None:
        raise RuntimeError('IopRootDeviceNode is absent from the kernel PDB')
    root = _u64(kernel_base + root_rva)
    if not _is_kernel_pointer(root):
        raise RuntimeError(f'invalid IopRootDeviceNode pointer: {root!r}')
    regex = re.compile(pattern, re.IGNORECASE)
    pending = [root]
    visited = set()
    rows = []
    while pending and len(visited) < 4096:
        node = pending.pop()
        if not _is_kernel_pointer(node) or node in visited:
            continue
        visited.add(node)
        sibling = _u64(node + 0)
        child = _u64(node + 8)
        if _is_kernel_pointer(sibling):
            pending.append(sibling)
        if _is_kernel_pointer(child):
            pending.append(child)
        instance = _unicode_string(node + 40)
        service = _unicode_string(node + 56)
        if not regex.search(instance + '\n' + service):
            continue
        row = {'node': node, 'instance': instance, 'service': service, 'state': _u32(node + 300), 'problem': _u32(node + 404), 'problem_status': _u32(node + 408), 'flags_18c': _u32(node + 396)}
        row['no_message_interrupts'] = None if row['flags_18c'] is None else bool(row['flags_18c'] & 1 << 17)
        state_name = _DEVNODE_STATE.get(row['state'], str(row['state']))
        print(f"PNP {instance or '<unnamed>'} service={service or '<none>'} state={state_name} problem={row['problem']} status={row['problem_status']:#010x}")
        flags_text = '?' if row['flags_18c'] is None else f"{row['flags_18c']:#010x}"
        print(f"    devnode+0x18C={flags_text} no_message_interrupts(bit17)={row['no_message_interrupts']}")
        if row['no_message_interrupts']:
            print('    -> MESSAGE INTERRUPTS DISABLED for this device node; IoConnectInterruptEx will silently fall back to line-based')
        row['requirements'] = _msi_decode_io_requirements(_u64(node + 440))
        row['resources'] = _msi_decode_cm_resource_list(_u64(node + 416))
        row['resources_translated'] = _msi_decode_cm_resource_list(_u64(node + 424))
        _msi_print_resources('requirements', row['requirements'])
        _msi_print_resources('resources(raw)', row['resources'])
        _msi_print_resources('resources(translated)', row['resources_translated'])
        rows.append(row)
    print(f'PNP msi-relevant devnodes={len(rows)} visited={len(visited)}')
    return rows

def win_msi_lines(dump_bytes=96):
    """Dump every registered line record, hunting the V2m MSI bank.

    The MsiAddress/MsiData offsets inside the private registered-line record
    are NOT assumed.  Each record is dumped raw and then searched for the
    doorbell constant, so the offset is reported as an observation rather than
    taken from a cached note.
    """
    kernel_base, _ = _kernel_base()
    selected = _u64(kernel_base + 12649320)
    if not _is_kernel_pointer(selected):
        raise RuntimeError(f'invalid selected interrupt controller: {selected!r}')
    unit = _u32(selected + 256)
    known_type = _u32(selected + 240)
    capabilities = _u32(selected + 244)
    print(f'MSI lines: controller={selected:#x} unit={unit} KnownType={known_type} Capabilities={capabilities:#x}')
    head = selected + 264
    current = _u64(head)
    seen = set()
    records = []
    while current != head and current not in seen and (len(seen) < 64):
        if not _is_kernel_pointer(current):
            raise RuntimeError(f'invalid registered-line pointer: {current!r}')
        seen.add(current)
        raw = _read(current, dump_bytes) or b''
        row = {'address': current, 'controller': _u32(current + 16), 'minimum': _u32(current + 20), 'maximum': _u32(current + 24), 'gsi_base': _u32(current + 28), 'type': _u32(current + 32), 'raw': raw.hex()}
        doorbell_at = []
        for offset in range(0, max(0, len(raw) - 8), 4):
            if struct.unpack_from('<Q', raw, offset)[0] == _MSI_DOORBELL:
                doorbell_at.append(offset)
        row['doorbell_offsets'] = doorbell_at
        if row['type'] == 7 and len(raw) >= 88:
            size_of_bitmap = struct.unpack_from('<I', raw, 72)[0]
            buffer_va = struct.unpack_from('<Q', raw, 80)[0]
            row['bitmap_size'] = size_of_bitmap
            row['bitmap_buffer'] = buffer_va
            row['bitmap_inline'] = buffer_va == current + 88
            words = (size_of_bitmap + 31) // 32 if size_of_bitmap else 0
            bits = 0
            ok = True
            for index in range(words):
                word = _u32(buffer_va + index * 4)
                if word is None:
                    ok = False
                    break
                bits |= word << index * 32
            if ok and size_of_bitmap:
                bits &= (1 << size_of_bitmap) - 1
                row['bitmap'] = bits
                row['allocated'] = bin(bits).count('1')
        records.append(row)
        gsi_text = 'none' if row['gsi_base'] == 4294967295 else str(row['gsi_base'])
        kind = 'MSI(7)' if row['type'] == 7 else str(row['type'])
        print(f"  {current:#x} ctl={row['controller']} type={kind} lines=[{row['minimum']},{row['maximum']}) gsi={gsi_text}")
        if doorbell_at:
            print(f'      doorbell {_MSI_DOORBELL:#x} found at record offsets {[hex(o) for o in doorbell_at]}')
        if 'bitmap' in row:
            size = row['bitmap_size']
            used = row['allocated']
            free = [row['minimum'] + bit for bit in range(size) if not row['bitmap'] >> bit & 1]
            taken = [row['minimum'] + bit for bit in range(size) if row['bitmap'] >> bit & 1]
            print(f"      ALLOC BITMAP size={size} inline={row['bitmap_inline']} value={row['bitmap']:#0{size // 4 + 2}x} allocated={used}/{size}")
            print(f"        allocated lines: {(taken if used else 'none')}")
            print(f"        free lines     : {(free if free else 'NONE')}")
            if used == size:
                print('        *** BANK EXHAUSTED: RtlFindClearBitsAndSet can never succeed, so HalpAllocateMsiLines fails for every device from now on, and the machine cannot recover without a reboot. ***')
                print('        These bits are SUCCESSFUL allocations, not failed ones. HalpInterruptRegisterLine zeroes the bitmap, and all three internal failure paths in HalpAllocateMsiLines converge on RtlClearBits(bitmap, startbit, count) at RVA 0x47d59c -- the kernel rolls its own failures back correctly.')
                print('        So the holder is the caller: pci.sys allocated via HalAddInterruptRemapping and never called the release side. HalpDeallocateMsiLines has exactly one caller, HalpInterruptUnmap, reached only through HalRemoveInterruptRemapping in HAL_PRIVATE_DISPATCH.')
                print('        Cross-check against gNtasiMsiSetLineStateCount: 0 there means no line was ever ENABLED, which is consistent -- allocation reserves the vector, the controller is only touched when a driver connects.')
            elif used:
                print('        (some lines are allocated; correlate the count against how many messages each devnode was granted)')
        print(f"      raw={row['raw']}")
        current = _u64(current)
    if current != head:
        raise RuntimeError('registered-line list is corrupt or exceeds 64 entries')
    msi = [r for r in records if r['type'] == 7]
    if not msi:
        print('  VERDICT: no InterruptLineMsi record is registered -- hypothesis H1.  Either NtasiHasT6020MsiBank() returned FALSE or the graft dropped the record.')
    else:
        for row in msi:
            print(f"  VERDICT: MSI bank registered at GSIVs [{row['gsi_base']}, {row['gsi_base'] + row['maximum'] - row['minimum']}) on unit {row['controller']}")
    return {'controller': selected, 'records': records}

def win_msi_aic_state(first=_MSI_AIC_FIRST, last=_MSI_AIC_LAST):
    """Read MASK_SET / HW_STATE for the whole physical MSI line bank."""
    lines = list(range(first, last))
    state = _aic_line_state(lines)
    print(f"MSI AIC bank [{first},{last}) base={state.get('base')!r}")
    if 'error' in state:
        print(f"  {state['error']}")
        return state
    unmasked = []
    asserted = []
    for line in lines:
        item = state['lines'][line]
        if item['masked'] is False:
            unmasked.append(line)
        if item['asserted']:
            asserted.append(line)
    print(f"  unmasked lines: {unmasked or 'none'}")
    print(f"  asserted lines: {asserted or 'none'}")
    if not unmasked:
        print('  READING: every MSI line is masked, so even a correctly programmed endpoint write could not be delivered.  That is expected if Windows never allocated a message interrupt.')
    return state
_APCIE_PORTS = (('port0', 23957897216), ('port1', 23974674432))
_APCIE_MSICFG = 292
_APCIE_MSIADDR_LO = 364
_APCIE_MSIADDR_HI = 368
_APCIE_MSIMAP = 14336
_APCIE_INTSTAT = 256
_APCIE_INT_MSI_ERR = 1 << 18
_APCIE_INT_MSI_BAD_DATA = 1 << 19

def win_msi_ports(ports=None, vectors=32):
    """Read the APCIE root-port MSI decoders and their error latches.

    This is the H4 discriminator, and it costs nothing.  PORT_INTSTAT bit 18
    (MSI_ERR) means the port could not deliver an inbound MSI write; bit 19
    (MSI_BAD_DATA) means the write's data payload fell outside the programmed
    vector map.  Either bit set proves the endpoint DID issue a doorbell write
    and the port rejected it.  Both clear, with an enabled decoder, means no
    endpoint ever wrote to the doorbell.
    """
    ports = ports if ports is not None else _APCIE_PORTS
    report = {}
    print('APCIE port MSI decoders')
    for label, base in ports:
        config = _phys32(base + _APCIE_MSICFG)
        address_lo = _phys32(base + _APCIE_MSIADDR_LO)
        address_hi = _phys32(base + _APCIE_MSIADDR_HI)
        intstat = _phys32(base + _APCIE_INTSTAT)
        row = {'base': base, 'config': config, 'address_lo': address_lo, 'address_hi': address_hi, 'intstat': intstat, 'msimap': []}
        report[label] = row
        enabled = None if config is None else bool(config & 1)
        print(f'  {label} base={base:#x} MSICFG={(config if config is None else hex(config))} ENABLE={enabled}')
        address = None
        if address_lo is not None and address_hi is not None:
            address = address_hi << 32 | address_lo
            row['address'] = address
            verdict = '== doorbell' if address == _MSI_DOORBELL else f'!= expected doorbell {_MSI_DOORBELL:#x}'
            print(f'      MSIADDR={address:#x} {verdict}')
        if intstat is None:
            print('      INTSTAT unreadable')
        else:
            bad = bool(intstat & _APCIE_INT_MSI_BAD_DATA)
            err = bool(intstat & _APCIE_INT_MSI_ERR)
            row['msi_err'] = err
            row['msi_bad_data'] = bad
            print(f'      INTSTAT={intstat:#010x} MSI_ERR={err} MSI_BAD_DATA={bad}')
            if bad or err:
                print('      -> an endpoint DID write the doorbell and the port rejected it (H4: delivery-side fault)')
        broken = []
        for index in range(vectors):
            slot = _phys32(base + _APCIE_MSIMAP + index * 4)
            row['msimap'].append(slot)
            if slot != 2147483648 | index:
                broken.append((index, slot))
        if broken:
            print(f'      msimap NOT identity at: {[(i, None if v is None else hex(v)) for i, v in broken]}')
        else:
            print(f'      msimap[0..{vectors - 1}] = 0x80000000|i (identity, ok)')
    return report
_MSI_HALEXT_MODULE = 'HalExtAppleInterruptController'
_MSI_HALEXT_COUNTERS = ('gNtasiMsiBankActive', 'gNtasiMsiProfileGeneration', 'gNtasiMsiProfileChipId', 'gNtasiMsiProfileNrIrq', 'gNtasiMsiProfileMismatchCount', 'gNtasiMsiSetLineStateCount', 'gNtasiMsiSetLineStateLastLine', 'gNtasiMsiSetLineStateLastEnabled', 'gNtasiMsiSetLineStateLastTargetMask', 'gNtasiMsiEnabledMask', 'gNtasiMsiEventCount', 'gNtasiMsiEventLastLine', 'gNtasiMsiEventCpuMask', 'gNtasiAicAcceptCount', 'gNtasiAicAcceptHardwareCount', 'gNtasiAicAcceptTimerCount', 'gNtasiAicAcceptIpiCount', 'gNtasiAicAcceptSpuriousCount', 'gNtasiAicAcceptFatalCount', 'gNtasiAicBridgeCount', 'gNtasiAicTimerEoiCount', 'gNtasiAicHardwareEoiCount', 'gNtasiAicIpiEoiCount', 'gNtasiAicIpiReplayCount', 'gNtasiAicEoiCount', 'gNtasiAicEoiSuccessCount', 'gNtasiAicEoiNoDepthCount', 'gNtasiAicEoiMismatchCount', 'gNtasiAicEoiOutOfOrderCount', 'gNtasiAicEoiCompleteErrorCount', 'gNtasiAicAcceptLastCpu', 'gNtasiAicAcceptLastDepth', 'gNtasiAicAcceptLastRaw', 'gNtasiAicAcceptLastLine', 'gNtasiAicAcceptLastResult', 'gNtasiAicEoiLastCpu', 'gNtasiAicEoiLastDepth', 'gNtasiAicEoiLastRaw', 'gNtasiAicEoiLastExpectedRaw', 'gNtasiAicEoiLastMatchIndex', 'gNtasiForwardSent', 'gNtasiForwardDispatched', 'gNtasiForwardDropped', 'gNtasiProgress', 'gNtasiTraceIndex', 'gNtasiReconcileRepairs', 'gNtasiReconcileLastRepairLine', 'gNtasiReconcileSweeps', 'gNtasiAliasSnapshotCount', 'gNtasiAliasSnapshotTruncated', 'gNtasiLineStateAdmitCount', 'gNtasiLineStateAdmitDisabled', 'gNtasiLineStateAdmitUnknownPolarity', 'gNtasiLineStateRejectCount', 'gNtasiLineStateRejectLastLine', 'gNtasiLineStateRejectLastTrigger', 'gNtasiLineStateRejectLastPolarity', 'gNtasiLineStateRejectLastFlags')
_MSI_HALEXT_ANCHOR = 'gNtasiMsiProfileExpectedNrIrq'
_MSI_HALEXT_ANCHOR_VALUE = 1961
_MSI_HALEXT_TRACE = 'gNtasiTrace'
_MSI_HALEXT_TRACE_LENGTH = 32
_NTASI_SELECTED_INTERRUPT_CONTROLLER_RVA = 0x00c10368
_NTASI_REGISTERED_INTERNAL_DATA_OFFSET = 0x10
_NTASI_REGISTERED_KNOWN_TYPE_OFFSET = 0xf0
_NTASI_REGISTERED_CAPABILITIES_OFFSET = 0xf4
_NTASI_REGISTERED_UNIT_ID_OFFSET = 0x100
_NTASI_AIC_NATIVE_CAPABILITIES = 0x72
_NTASI_AIC_NATIVE_CALLBACKS = (
    ('InitializeLocalUnit', 0x20, 'AppleAicInitializeLocalUnit'),
    ('InitializeIoUnit', 0x28, 'AppleAicInitializeIoUnit'),
    ('SetPriority', 0x30, 'AppleAicSetPriority'),
    ('AcceptAndGetSource', 0x58, 'AppleAicAcceptAndGetSource'),
    ('EndOfInterrupt', 0x60, 'AppleAicEndOfInterrupt'),
    ('SetLineState', 0x70, 'AppleAicSetLineState'),
    ('RequestInterrupt', 0x78, 'AppleAicRequestInterrupt'),
    ('StartProcessor', 0x80, 'AppleAicStartProcessor'),
    ('DeinitializeLocalUnit', 0xa8, 'AppleAicDeinitializeLocalUnit'),
    ('DeinitializeIoUnit', 0xb0, 'AppleAicDeinitializeIoUnit'),
    ('DeactivateInterrupt', 0xc0, 'AppleAicEndOfInterrupt'),
)
_NTASI_STEP_NAMES = {1: 'ENTER', 2: 'GROUP_REJECT', 3: 'NO_DESCRIPTOR', 4: 'EXTRA_DESCRIPTOR', 5: 'REGISTER_ENTER', 6: 'ALREADY', 7: 'DESC_LENGTH', 8: 'FIRMWARE', 9: 'PINNED_KERNEL', 10: 'PERMANENT_ADDR', 11: 'MAP_IO', 12: 'CAPABILITIES', 13: 'RETURN', 14: 'REGCTL_RETURNED', 15: 'CARRIER_MISSING', 16: 'CARRIER_TOPOLOGY', 17: 'CARRIER_REMOVED', 18: 'SOC_GATE_MISSING', 20: 'LOCALUNIT_ENTER', 21: 'LOCALUNIT_BADARG', 22: 'LOCALUNIT_OK', 23: 'IOUNIT_ENTER', 24: 'IOUNIT_NOTREADY', 25: 'IOUNIT_ALREADY', 26: 'IOUNIT_BANKFAIL', 27: 'LINES_FAIL', 28: 'IOUNIT_CFGFAIL', 29: 'IOUNIT_OK', 30: 'SETLINE_ENTER', 31: 'SETLINE_FAIL', 32: 'LINES_EARLY', 33: 'LINES_EARLY_FAIL', 34: 'LINES_EARLY_OK', 35: 'LOCAL_UNIT_READY', 36: 'LOCAL_LINE_ON', 37: 'CARRIER_TIMER_ON', 38: 'ALIAS', 39: 'MSI_PROFILE_MISS', 40: 'LINE_STATE_REJECT'}

def _msi_halext_map_symbols(map_path):
    """Parse `name -> RVA` out of an lld-link .map file."""
    symbols = {}
    text = Path(map_path).read_text(errors='replace')
    for line in text.splitlines():
        fields = line.split()
        if len(fields) < 3 or ':' not in fields[0]:
            continue
        name = fields[1]
        try:
            va = int(fields[2], 16)
        except ValueError:
            continue
        symbols.setdefault(name, va)
    return symbols

def _msi_halext_map_image_base(map_path):
    """Return the link-time base from a .map's 'Preferred load address' line.

    This is the authoritative source and must be preferred over the live PE
    header: the NT loader rewrites OptionalHeader.ImageBase in the in-memory
    image to the address it actually relocated to, so reading it back yields
    the RUNTIME base.  Subtracting that from the map's linked VAs produced
    wildly wrong RVAs and made every HAL extension counter read as None -- the
    "bank NOT armed" line in earlier captures is that bug, not a measurement.
    """
    for line in Path(map_path).read_text(errors='replace').splitlines():
        if 'preferred load address is' in line.lower():
            try:
                return int(line.split()[-1], 16)
            except (ValueError, IndexError):
                return None
    return None

def _msi_pe_image_base(base):
    """Return a loaded PE's link-time OptionalHeader.ImageBase, or None.

    Anchored, not cached: e_lfanew is read from the DOS header, the PE
    signature and the PE32+ magic are both checked, and only then is ImageBase
    taken from OptionalHeader+24.
    """
    dos = _read(base, 64)
    if not dos or dos[:2] != b'MZ':
        return None
    pe_offset = struct.unpack_from('<I', dos, 60)[0]
    if pe_offset > 4096:
        return None
    signature = _read(base + pe_offset, 4)
    if signature != b'PE\x00\x00':
        return None
    optional = base + pe_offset + 24
    magic = _u16(optional)
    if magic != 523:
        return None
    return _u64(optional + 24)
_MSI_KERNEL_GLOBALS = (('HalpMsiLinesRegistered', 12935736, 1, 'set iff a Type==7 line registered; the default MSI-supported answer'), ('HalpInterruptMsiOverrideFlags', 12649368, 4, 'bit0 ForceMSI, bit1 DisallowMsi (registry overrides)'), ('HalpInterruptMsiSupported', 12649360, 4, 'cached HalpInterruptIsMsiSupported answer'), ('HalpInterruptMsiSupportDetermined', 12649376, 4, 'nonzero once the cached answer is final (errata failure caches FALSE)'), ('HalpInterruptPerDeviceMsiLimit', 12597880, 4, 'max messages any one device may be granted; 0 would suppress MSI'))

def win_msi_kernel_gate():
    """Read the kernel globals that decide HalpInterruptIsMsiSupported.

    The single most important line of output is HalpMsiLinesRegistered: if it
    is 1, our V2m registration flipped the kernel's MSI switch and the whole
    'is MSI even enabled' family of hypotheses dies at once.
    """
    kernel_base, _ = _kernel_base()
    symbols = _get_symbols()
    report = {}
    print('Kernel MSI gate')
    for name, session_rva, size, meaning in _MSI_KERNEL_GLOBALS:
        rva = symbols.exact(name)
        provenance = 'pdb'
        if rva is None:
            rva = session_rva
            provenance = 'SESSION-RVA-UNVERIFIED'
        elif rva != session_rva:
            print(f'  WARNING {name}: PDB rva {rva:#x} != session rva {session_rva:#x} -- trusting the PDB')
        value = _u8(kernel_base + rva) if size == 1 else _u32(kernel_base + rva)
        report[name] = {'rva': rva, 'value': value, 'provenance': provenance}
        print(f"  {name:<36} rva={rva:#x} [{provenance}] = {('?' if value is None else hex(value))}  ({meaning})")
    registered = report.get('HalpMsiLinesRegistered', {}).get('value')
    flags = report.get('HalpInterruptMsiOverrideFlags', {}).get('value')
    if flags is not None and flags & 2:
        print('  READING: DisallowMsi override is SET -- MSI is disabled by registry/errata regardless of our registration.')
    elif flags is not None and flags & 1:
        print('  READING: ForceMSI override is set -- MSI reports supported unconditionally.')
    elif registered == 1:
        print('  READING: MSI gate is OPEN via our Type==7 line registration; any missing MSI is downstream of HalpInterruptIsMsiSupported.')
    elif registered == 0:
        print('  READING: gate CLOSED -- no Type==7 line reached HalpInterruptRegisterLine on this boot (contradicts a registered V2m record; if win_msi_lines shows type=7, suspect the graft ran before/without the tail store).')
    return report
_ARBITER_ALLOCATION_OFFSET = 40
_ARBITER_POSSIBLE_ALLOCATION_OFFSET = 48
_RANGE_LIST_COUNT_OFFSET = 20
_RANGE_ENTRY_LINK_OFFSET = 40
_RANGE_ENTRY_SIZE = 56
_MSI_TOKEN_FLOOR = 4294967040

def _decode_range_entry(link):
    """Decode one RTLP_RANGE_LIST_ENTRY from the address of its ListEntry.

    Field offsets come from RtlAddRange (RVA 0x9059a0), which builds an entry:
        stp  x23, x22, [x19]        -> Start +0x00, End +0x08
        stp  x25, x24, [x19, #0x10] -> UserData +0x10, Owner +0x18
        strb w26, [x19, #0x20]      -> Attributes +0x20
        strb wzr, [x19, #0x21]      -> PublicFlags +0x21
        strh wzr, [x19, #0x22]      -> PrivateFlags +0x22
    and RtlFreeRangeList's `sub x0, x8, #0x28` for ListEntry +0x28.

    RtlGetFirstRange (0x905e70) shows PrivateFlags bit 0 marks a MERGED entry,
    whose children hang off Merged.ListHead at +0x10 -- so for a merged entry
    the UserData/Owner slots are a LIST_ENTRY, not pointers to decode.
    """
    entry = link - _RANGE_ENTRY_LINK_OFFSET
    raw = _read(entry, _RANGE_ENTRY_SIZE)
    if raw is None or len(raw) != _RANGE_ENTRY_SIZE:
        return None
    start, end, user_data, owner = struct.unpack_from('<QQQQ', raw, 0)
    attributes, public_flags, private_flags = struct.unpack_from('<BBH', raw, 32)
    merged = bool(private_flags & 1)
    return {'entry': entry, 'start': start, 'end': end, 'attributes': attributes, 'public_flags': public_flags, 'private_flags': private_flags, 'merged': merged, 'owner': None if merged else owner, 'user_data': None if merged else user_data, 'raw': raw.hex()}

def _walk_range_list(address, limit=512):
    """Walk an RTL_RANGE_LIST from BOTH ends, and say why it stopped.

    Entries live in PAGED pool (RtlAddRange allocates from a paged lookaside
    list), so from the HV shell at an arbitrary stop a read can simply fail
    part-way through a long list.  A forward-only walk then ends silently and
    looks like a short list, which is exactly how a 1-of-1282 walk got reported
    as "nothing above 1023 was ever arbitrated here".

    RTL range lists are kept sorted by Start, so walking backward from
    ListHead.Blink yields the HIGHEST ranges -- which is the end that actually
    matters for a GSIV-ceiling question.  Both directions are reported, and the
    caller must treat forward+backward < count as an incomplete result.
    """
    if not _is_kernel_pointer(address):
        return {'error': f'not a kernel pointer: {address!r}'}
    result = {'address': address, 'flags': _u32(address + 16), 'count': _u32(address + _RANGE_LIST_COUNT_OFFSET), 'stamp': _u32(address + 24), 'header_raw': (_read(address, 32) or b'').hex(), 'forward': [], 'backward': []}
    for direction, link_offset in (('forward', 0), ('backward', 8)):
        current = _u64(address + link_offset)
        seen = set()
        reason = 'reached the head'
        while True:
            if current is None:
                reason = 'read failed (page not resident?)'
                break
            if current == address:
                break
            if current in seen:
                reason = 'cycle'
                break
            if len(result[direction]) >= limit:
                reason = f'hit limit={limit}'
                break
            seen.add(current)
            item = _decode_range_entry(current)
            if item is None:
                reason = f'entry read failed at {current:#x}'
                break
            result[direction].append(item)
            current = _u64(current + link_offset)
        result[direction + '_stop'] = reason
    result['backward'].reverse()
    walked = len(result['forward']) + len(result['backward'])
    result['walked'] = walked
    result['complete'] = result['count'] is not None and walked >= result['count']
    return result

def win_irq_arbiter(limit=256):
    """Dump IopRootIrqArbiter's range lists -- who owns which GSIV.

    This is the one measurement that separates the two live theories about the
    code-12 on Wi-Fi/BT/SD, and it is read-only.

      * ntoskrnl's own root IRQ arbiter grants any vector in the requested
        [Minimum, Maximum] that is not already in this list.  IopIrqUnpack-
        Requirement (RVA 0x6a1ce0) copies MinimumVector/MaximumVector straight
        out of the descriptor and reports Length = Alignment = 1, and
        ArbFindSuitableRange (0x6751d0) then calls RtlFindRange over
        Arbiter->PossibleAllocation.  There is no ceiling on the vector number
        anywhere on that path.
      * Therefore, if the failing devices' line-based alternative really is
        arbitrated HERE, a request for [0, 0xFFFFFFFF] could only fail if this
        list already covers essentially the whole 32-bit space.  If the list is
        small, the arbiter that refused them is NOT this one -- it belongs to a
        bus driver above them (acpi.sys attaches one to a PCI root bridge and
        derives its pool from _PRT, which this platform's PCI0 does not have).

    Read the entry list against the GSIVs that DO work: XHC1 = 37, ANS = 38,
    XHC2 = 39, MTP0 = 677.  If those appear here, this arbiter is the one that
    serves the ACPI devices, and its contents bound what a fixed _CRS GSIV can
    ever be.
    """
    kernel_base, _ = _kernel_base()
    symbols = _get_symbols()
    rva = symbols.exact('IopRootIrqArbiter')
    provenance = 'pdb'
    if rva is None:
        rva = 14480672
        provenance = 'SESSION-RVA-UNVERIFIED'
    arbiter = kernel_base + rva
    report = {'arbiter': arbiter, 'rva': rva, 'provenance': provenance}
    print(f'Root IRQ arbiter  IopRootIrqArbiter @ {arbiter:#x} (rva {rva:#x} [{provenance}])')
    for label, offset in (('Allocation', _ARBITER_ALLOCATION_OFFSET), ('PossibleAllocation', _ARBITER_POSSIBLE_ALLOCATION_OFFSET)):
        pointer = _u64(arbiter + offset)
        walk = _walk_range_list(pointer, limit=limit) if pointer else {'error': 'NULL'}
        report[label] = walk
        if walk.get('error'):
            print(f"  {label:<19}: {walk['error']}")
            continue
        print(f"  {label:<19}: {pointer:#x} count={walk['count']} flags={walk['flags']:#x} stamp={walk['stamp']} walked={walk['walked']} complete={walk['complete']}")
        print(f"      header raw={walk['header_raw']}")
        for direction in ('forward', 'backward'):
            entries = walk[direction]
            print(f"      {direction}: {len(entries)} entr(ies), stopped: {walk[direction + '_stop']}")
            for item in entries:
                if item['merged']:
                    owner = 'merged'
                else:
                    owner = f"owner={item['owner']:#x}"
                    described = _describe_device_object(item['owner'])
                    if described and described.get('usable'):
                        item['owner_driver'] = described.get('driver')
                        owner += f" ({described.get('driver')})"
                token = _MSI_TOKEN_FLOOR <= item['start'] <= 4294967295
                item['message_token'] = token
                print(f"        [{item['start']:#x}..{item['end']:#x}] {('MSI-TOKEN ' if token else '')}{owner} attr={item['attributes']:#04x} public={item['public_flags']:#04x} priv={item['private_flags']:#06x}")
    allocation = report.get('Allocation', {})
    if allocation.get('error'):
        return report
    walked = allocation.get('walked', 0)
    count = allocation.get('count')
    if not allocation.get('complete'):
        print(f'  INCOMPLETE: walked {walked} of {count} entries -- the list lives in PAGED pool and could not be traversed here.')
        print('  NO CONCLUSION about the arbitrated GSIV range is available from this dump.  Re-run at a different stop, or raise limit=.')
        return report
    entries = (allocation.get('forward') or []) + (allocation.get('backward') or [])
    if not entries:
        print('  READING: pool is genuinely EMPTY (count==0), so this arbiter granted nothing and is not the one that refused the PCI devices.')
        return report
    tokens = [item for item in entries if item.get('message_token')]
    lines = [item for item in entries if not item.get('message_token')]
    print(f'  message-token entries: {len(tokens)}   line entries: {len(lines)}')
    if tokens:
        owners = sorted({item.get('owner_driver') or '?' for item in tokens})
        print(f"  READING: this arbiter DOES service message interrupts (owners: {', '.join(owners)}).  MSI arbitration reaches it, so a device still at problem=12 is being refused here and the pool/ordering is the thing to look at -- not a missing _PRT.")
    else:
        print('  READING: NO message-token entry in this arbiter.  Either no MSI request ever succeeded anywhere, or PCI interrupts are arbitrated by a different instance (acpi.sys attaches one to a PCI root bridge and derives its pool from _PRT).')
    if lines:
        highest = max((item['end'] for item in lines))
        print(f'  highest non-token vector: {highest:#x} ({highest})')
        if highest < 1024:
            print('  READING: nothing at or above 1024 was ever granted here, consistent with the fixed-GSIV ceiling that forces the CSRT ALI2 aliases.')
        else:
            print('  READING: a vector at or above 1024 WAS granted here, which refutes the architectural-SPI-ceiling theory.')
        known = {37: 'XHC1', 38: 'ANS', 39: 'XHC2', 677: 'MTP0'}
        seen = sorted({gsiv for gsiv in known if any((item['start'] <= gsiv <= item['end'] for item in lines))})
        if seen:
            print('  aliased ACPI GSIVs present here: ' + ', '.join((f'{gsiv}({known[gsiv]})' for gsiv in seen)) + ' -- so this instance serves the \\_SB devices.')
        else:
            print('  none of the known-good ACPI GSIVs (37/38/39/677) are in this pool, so it is NOT the instance that granted them.')
    return report
_ALIAS_SNAPSHOT_MAGIC = 844319809
_ALIAS_SNAPSHOT_MAX = 16

def win_aic_aliases(map_path=None):
    """Read the HAL extension's alias table AS PARSED, not as emitted.

    The CSRT tells you what Mu intended.  This tells you what the extension
    actually believes, which is the only way to test "does the alias table
    degrade when the alias SET changes".  Compare the two directly.

    Layout is deliberately struct-free so no offset has to be trusted:
    gNtasiAliasSnapshotMagic is statically initialised to 'ALS2' (so a wrong
    address cannot fake it), gNtasiAliasSnapshotCount is how many entries the
    parser admitted, and gNtasiAliasSnapshot is a flat u32 array of
    (published_gsiv, physical_irq) pairs written immediately after
    ntasi_aic_native_parse_alias_tail() returned OK.
    """
    module, symbols, image_base = _msi_halext_resolve(map_path)
    if module is None:
        return None
    report = {'module': module, 'entries': []}

    def read(name, index=0):
        va = symbols.get(name)
        if va is None:
            return None
        rva = va - image_base + index * 4
        if not 0 <= rva < module['size']:
            return None
        return _u32(module['base'] + rva)
    magic = read('gNtasiAliasSnapshotMagic')
    if magic != _ALIAS_SNAPSHOT_MAGIC:
        print(f"  alias snapshot magic={magic!r}, expected {_ALIAS_SNAPSHOT_MAGIC:#x} ('ALS2') -- this HAL build has no snapshot, or the map does not describe it. Nothing read.")
        report['magic_ok'] = False
        return report
    report['magic_ok'] = True
    count = read('gNtasiAliasSnapshotCount')
    truncated = read('gNtasiAliasSnapshotTruncated')
    report['count'] = count
    report['truncated'] = truncated
    print(f'HAL alias table AS PARSED: count={count} truncated={truncated}')
    if not count:
        print('  (empty -- the CSRT carried no ALI2 tail, or it parsed to zero entries; note the parser is fail-closed, so a malformed tail would have rejected the whole CSRT instead)')
        return report
    for index in range(min(count, _ALIAS_SNAPSHOT_MAX)):
        published = read('gNtasiAliasSnapshot', index * 2)
        physical = read('gNtasiAliasSnapshot', index * 2 + 1)
        report['entries'].append({'published': published, 'physical': physical})
        print(f'  [{index}] published GSIV {published} <-> physical AIC line {physical}')
    if truncated:
        print(f'  WARNING: the parser holds more than {_ALIAS_SNAPSHOT_MAX} aliases; this snapshot is truncated and the tail is not shown.')
    return report

def _msi_halext_anchor_check(module, symbols, image_base):
    """Decide whether a .map actually describes the loaded image.

    Returns (description, None) on success or (None, reason) on rejection.

    Two independent checks, because neither alone is sufficient:

    * gNtasiMsiProfileExpectedNrIrq is `static volatile ULONG = 1961`, so it
      holds 1961 before a single instruction runs and a wrong address cannot
      fake it.  But it is never *read* by the extension, so a link with
      /OPT:REF discards it -- it is genuinely absent from the deployed
      msi-observability build's map -- and its absence must not be fatal.
    * gNtasiTrace / gNtasiTraceIndex exist in every build.  NTASI_MARK(
      NTASI_STEP_ENTER) is the first statement of AddResourceGroup, so a live
      image always has TraceIndex in 1..32 with Trace[0] == 1 and every
      recorded step a defined code.  Random .bss read through a wrong map
      essentially never satisfies that.

    Size alone is worthless here: SizeOfImage is page-rounded, and the map that
    produced the misleading 2026-07-30 counters matched the loaded image's
    307200 exactly while still being the wrong binary.
    """
    notes = []
    expected_va = symbols.get(_MSI_HALEXT_ANCHOR)
    if expected_va is not None:
        rva = expected_va - image_base
        if not 0 <= rva < module['size']:
            return (None, f'{_MSI_HALEXT_ANCHOR} rva {rva:#x} outside the image')
        value = _u32(module['base'] + rva)
        if value != _MSI_HALEXT_ANCHOR_VALUE:
            return (None, f'{_MSI_HALEXT_ANCHOR}={value} but it is statically initialised to {_MSI_HALEXT_ANCHOR_VALUE}')
        notes.append(f'{_MSI_HALEXT_ANCHOR}={value}')
    else:
        notes.append(f'{_MSI_HALEXT_ANCHOR} absent (linker dropped it)')
    index_va = symbols.get('gNtasiTraceIndex')
    trace_va = symbols.get(_MSI_HALEXT_TRACE)
    if index_va is None or trace_va is None:
        return (None, 'no gNtasiTrace/gNtasiTraceIndex to validate against')
    index_rva = index_va - image_base
    trace_rva = trace_va - image_base
    if not (0 <= index_rva < module['size'] and 0 <= trace_rva < module['size']):
        return (None, 'trace symbols fall outside the loaded image')
    used = _u32(module['base'] + index_rva)
    if used is None or not 1 <= used <= _MSI_HALEXT_TRACE_LENGTH:
        return (None, f'gNtasiTraceIndex={used} is not in 1..{_MSI_HALEXT_TRACE_LENGTH}; this is not our .data')
    steps = []
    for slot in range(used):
        step = _u32(module['base'] + trace_rva + slot * 4)
        if step is None:
            return (None, f'gNtasiTrace[{slot}] unreadable')
        if step not in _NTASI_STEP_NAMES:
            return (None, f'gNtasiTrace[{slot}]={step} is not a defined step')
        steps.append(step)
    if steps[0] != 1:
        return (None, f'gNtasiTrace[0]={steps[0]}, but AddResourceGroup always records NTASI_STEP_ENTER(1) first')
    notes.append(f'gNtasiTraceIndex={used} trace[0]=ENTER')
    return (', '.join(notes), None)

def _msi_halext_resolve(map_path=None):
    """Locate the loaded HAL extension and the .map that provably describes it.

    Returns (module, symbols, image_base) or (None, None, None).  Shared by
    every reader that needs an RVA inside the extension, so map selection can
    never diverge between them.
    """
    kernel_base, _ = _kernel_base()
    modules = _loaded_modules(kernel_base)
    module = None
    for item in modules:
        if _MSI_HALEXT_MODULE.lower() in item['name'].lower():
            module = item
            break
    if module is None:
        print(f'HALEXT counters: {_MSI_HALEXT_MODULE} is not loaded')
        return (None, None, None)
    print(f"HALEXT counters: {module['name']} base={module['base']:#x} size={module['size']:#x}")
    candidates = [Path(map_path)] if map_path is not None else sorted(_REPO.glob('build/**/HalExtAppleInterruptController.map'), key=lambda path: path.stat().st_mtime, reverse=True)
    if not candidates:
        print('  no .map found under build/; pass map_path=')
        return (None, None, None)
    chosen = None
    for candidate in candidates:
        symbols = _msi_halext_map_symbols(candidate)
        if not symbols:
            continue
        image_base = _msi_halext_map_image_base(candidate)
        source = "map 'Preferred load address'"
        if image_base is None:
            header_base = _msi_pe_image_base(module['base'])
            if header_base is None or header_base == module['base']:
                continue
            image_base, source = (header_base, 'live PE OptionalHeader')
        anchor, reason = _msi_halext_anchor_check(module, symbols, image_base)
        if anchor is None:
            print(f'  reject {candidate.parent.name}: {reason}')
            continue
        chosen = (candidate, symbols, image_base, source, anchor)
        break
    if chosen is None:
        print(f'  NO MAP MATCHES THE LOADED IMAGE ({len(candidates)} tried).')
        print('  REFUSING to report counters; every value would be fiction.')
        print('  This is not a hardware finding -- it means the deployed binary is not any build whose map is under build/.')
        print(f"  Identify it: sha256 the running {_MSI_HALEXT_MODULE}.sys, match it to the build that produced it, and pass that directory's map as map_path=.")
        print(f"  loaded image size={module['size']:#x}, but note SizeOfImage is page-rounded and matches across builds -- it is NOT proof.")
        return (None, None, None)
    map_path, symbols, image_base, source, anchor = chosen
    print(f'  map: {map_path}')
    print(f'  anchor OK ({anchor}) -- this map describes the loaded image')
    print(f"  link-time ImageBase={image_base:#x} [{source}] runtime base={module['base']:#x}")
    return (module, symbols, image_base)

def _msi_halext_native_controller(module, symbols, image_base):
    """Prove that the selected Unit-0 record executes this HAL's callbacks.

    Windows 26200 has already materialized fixed routing against its GICv3
    Unit-0 record before the last AP permits the AIC handoff.  The HAL therefore
    preserves that record (including KnownType=4), but replaces its complete
    function table, private-data pointer, capabilities, and IPI line owner.
    KnownType alone cannot distinguish that mature native-AIC owner from the
    inbox GIC.  Exact callback pointers can.
    """
    kernel_base, _ = _kernel_base()
    selected = _u64(kernel_base + _NTASI_SELECTED_INTERRUPT_CONTROLLER_RVA)
    report = {'selected': selected, 'native_callback_owner': False,
              'callbacks': {}}
    if not _is_kernel_pointer(selected):
        print(f'  selected controller pointer is invalid: {selected!r}')
        return report

    known_type = _u32(selected + _NTASI_REGISTERED_KNOWN_TYPE_OFFSET)
    capabilities = _u32(selected + _NTASI_REGISTERED_CAPABILITIES_OFFSET)
    unit = _u32(selected + _NTASI_REGISTERED_UNIT_ID_OFFSET)
    internal_data = _u64(selected + _NTASI_REGISTERED_INTERNAL_DATA_OFFSET)
    internal_in_image = (
        internal_data is not None and
        module['base'] <= internal_data < module['base'] + module['size']
    )
    report.update({
        'known_type': known_type, 'capabilities': capabilities, 'unit': unit,
        'internal_data': internal_data, 'internal_data_in_image': internal_in_image,
    })
    print(
        f'  selected controller={selected:#x} unit={unit} '
        f'KnownType={known_type} Capabilities={capabilities:#x} '
        f'InternalData={internal_data:#x}'
    )

    callbacks_exact = True
    for label, offset, symbol in _NTASI_AIC_NATIVE_CALLBACKS:
        symbol_va = symbols.get(symbol)
        actual = _u64(selected + offset)
        expected = (
            module['base'] + symbol_va - image_base
            if symbol_va is not None else None
        )
        exact = expected is not None and actual == expected
        report['callbacks'][label] = {
            'actual': actual, 'expected': expected, 'symbol': symbol,
            'exact': exact,
        }
        callbacks_exact = callbacks_exact and exact
        actual_text = '?' if actual is None else f'{actual:#x}'
        expected_text = '?' if expected is None else f'{expected:#x}'
        print(
            f'    {label:<25} actual={actual_text} '
            f'expected={expected_text} {"EXACT" if exact else "MISMATCH"}'
        )

    native = (
        unit == 0 and known_type in (4, 6) and
        capabilities == _NTASI_AIC_NATIVE_CAPABILITIES and
        internal_in_image and callbacks_exact
    )
    report['native_callback_owner'] = native
    report['preserved_gic_shell'] = native and known_type == 4
    if native and known_type == 4:
        print(
            '  NATIVE AIC OWNER: exact HAL callbacks on the intentionally '
            'preserved Windows GICv3-shaped Unit-0 shell'
        )
    elif native:
        print('  NATIVE AIC OWNER: exact HAL callbacks on a BCM-class Unit-0 record')
    else:
        print(
            '  NOT NATIVE AIC: selected controller callbacks/capabilities do '
            'not match this loaded HAL image'
        )
    return report

def win_msi_halext(map_path=None):
    """Read the HAL extension's MSI counters out of the live module.

    Requires the MSI-observability HAL build, and — critically — requires the
    .map of the binary that was ACTUALLY DEPLOYED.  Map selection is by anchor,
    never by mtime: the newest map under build/ is whatever was compiled last,
    which on 2026-07-30 was a different binary from the running one and turned
    every counter into a confident zero.  If no map anchors, this reports that
    and reads nothing, because a wrong address here does not look wrong.
    """
    module, symbols, image_base = _msi_halext_resolve(map_path)
    if module is None:
        return None
    report = {'module': module, 'values': {}}
    report['controller'] = _msi_halext_native_controller(
        module, symbols, image_base
    )
    for name in _MSI_HALEXT_COUNTERS:
        va = symbols.get(name)
        if va is None:
            print(f"  {name:<36} <absent from this build's map>")
            continue
        rva = va - image_base
        if rva >= module['size']:
            print(f'  {name:<36} rva {rva:#x} outside the loaded image')
            continue
        value = _u32(module['base'] + rva)
        report['values'][name] = value
        suffix = ''
        if name == 'gNtasiProgress' and value in _NTASI_STEP_NAMES:
            suffix = f'  ({_NTASI_STEP_NAMES[value]})'
        print(f"  {name:<36} rva={rva:#08x} = {('?' if value is None else hex(value))}{suffix}")
    values = report['values']
    trace_va = symbols.get(_MSI_HALEXT_TRACE)
    used = values.get('gNtasiTraceIndex')
    if trace_va is not None:
        trace_rva = trace_va - image_base
        steps = []
        for index in range(min(used or _MSI_HALEXT_TRACE_LENGTH, _MSI_HALEXT_TRACE_LENGTH)):
            step = _u32(module['base'] + trace_rva + index * 4)
            if step is None:
                break
            steps.append(step)
        report['trace'] = steps
        rendered = ' -> '.join((f"{step}:{_NTASI_STEP_NAMES.get(step, '?')}" for step in steps))
        print(f"  gNtasiTrace[0..{len(steps)}) = {rendered or '<empty>'}")
        if 40 in steps:
            print('  READING: step 40 LINE_STATE_REJECT fired -- the HAL extension answered STATUS_NOT_SUPPORTED to a SetLineState. If the caller was KiIntSteerSetDestination that is a fatal 0xA0 (Arg2 0x102, Arg4 0xC00000BB).  Read gNtasiLineStateRejectLastTrigger/LastPolarity/LastLine above for the exact state we could not express.')
        if 39 in steps:
            print('  READING: step 39 MSI_PROFILE_MISS fired -- the T6020 gate RAN and rejected this SoC (generation/chip_id/nr_irq did not match); compare the profile globals against 2/0x6020/1961.')
        elif steps and (not values.get('gNtasiMsiBankActive')):
            print('  READING: the gate never recorded a miss and the bank is not armed.  If the kernel independently shows a Type==7 record, these counters are NOT describing that record -- re-check which binary is deployed.')
    if values.get('gNtasiMsiBankActive'):
        connected = values.get('gNtasiMsiEnabledMask') or 0
        lines = [_MSI_AIC_FIRST + bit for bit in range(32) if connected & 1 << bit]
        print(f"  READING: bank armed; Windows has connected AIC lines {lines or 'NONE'}")
        events = values.get('gNtasiMsiEventCount')
        if lines and (not events):
            print('           connected but zero EVENTs -- the endpoint has never written the doorbell, or the port dropped it (check win_msi_ports INTSTAT).')
        elif events:
            print(f"           {events} MSI EVENT(s) reached the AIC on CPU mask {values.get('gNtasiMsiEventCpuMask'):#x} -- delivery works to the controller; anything missing is above it.")
    elif 'gNtasiMsiBankActive' in values:
        print('  READING: bank NOT armed here.  Before believing that, check SECTION 2: NtasiHasT6020MsiBank() writes the profile globals unconditionally and the Type==7 [1672,1704) record is built ONLY inside `if (NtasiHasT6020MsiBank(...))`.  If that record exists, this counter is describing a different binary and the anchor check above is the thing that failed.')
    return report

def win_msi(save=True):
    """One-shot MSI diagnosis: config space, devnodes, HAL lines, AIC bank.

    Run this at a stop AFTER the Wi-Fi / BT / SD drivers have had a chance to
    start.  The four sections map one-to-one onto the four hypotheses in this
    module's header comment.
    """
    report = {}
    print('=' * 72)
    print('SECTION 1/9  PCI capability state (did Windows enable MSI at all?)')
    print('=' * 72)
    report['config'] = win_msi_config()
    print()
    print('=' * 72)
    print('SECTION 2/9  HAL registered line records (is the V2m bank there?)')
    print('=' * 72)
    try:
        report['lines'] = win_msi_lines()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['lines_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 3/9  Kernel MSI gate (HalpInterruptIsMsiSupported inputs)')
    print('=' * 72)
    try:
        report['kernel_gate'] = win_msi_kernel_gate()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['kernel_gate_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 4/9  PnP resources (did anyone ask for a message?)')
    print('=' * 72)
    try:
        report['devnodes'] = win_msi_devnodes()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['devnodes_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 5/9  Root IRQ arbiter pool (which GSIVs were ever granted?)')
    print('=' * 72)
    try:
        report['irq_arbiter'] = win_irq_arbiter()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['irq_arbiter_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 6/9  AIC MSI line bank state')
    print('=' * 72)
    try:
        report['aic'] = win_msi_aic_state()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['aic_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 7/9  APCIE port decoders and MSI error latches')
    print('=' * 72)
    try:
        report['ports'] = win_msi_ports()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['ports_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 8/9  HAL extension MSI counters (needs the new HAL build)')
    print('=' * 72)
    try:
        report['halext'] = win_msi_halext()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['halext_error'] = repr(error)
    print()
    print('=' * 72)
    print('SECTION 9/9  HAL alias table AS PARSED (vs what the CSRT emitted)')
    print('=' * 72)
    try:
        report['aliases'] = win_aic_aliases()
    except Exception as error:
        print(f'  failed: {error!r}')
        report['aliases_error'] = repr(error)
    if save:
        _OUT.mkdir(parents=True, exist_ok=True)
        stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        path = _OUT / f'{stamp}-msi-diagnosis.json'
        path.write_text(json.dumps(report, indent=2, default=str) + '\n')
        print(f'\nsaved: {path}')
        report['path'] = str(path)
    return report
_EPROCESS_26200 = {'UniqueProcessId': 448, 'ActiveProcessLinks': 456, 'Flags2': 480, 'Flags': 484, 'CreateTime': 488, 'Peb': 720, 'ImageFilePointer': 800, 'ImageFileName': 808, 'ThreadListHead': 864, 'ActiveThreads': 880, 'LastThreadExitStatus': 892, 'ExitStatus': 1556}
_EPROCESS_IMAGE_NAME_LEN = 15
_EPROCESS_BREAK_ON_TERMINATION = 1 << 13
_KTHREAD_PROCESS = 576
_KOBJECT_PROCESS = 3
_KOBJECT_THREAD = 6
_EXIT_STATUS_NAMES = {0: 'STATUS_SUCCESS (clean exit)', 1073807364: 'DBG_TERMINATE_PROCESS (killed by debugger/other party)', 3221225477: 'STATUS_ACCESS_VIOLATION', 3221225478: 'STATUS_IN_PAGE_ERROR', 3221225480: 'STATUS_INVALID_HANDLE', 3221225495: 'STATUS_NO_MEMORY', 3221225501: 'STATUS_ILLEGAL_INSTRUCTION', 3221225506: 'STATUS_ACCESS_DENIED', 3221225509: 'STATUS_NONCONTINUABLE_EXCEPTION', 3221225595: 'STATUS_INVALID_IMAGE_FORMAT', 3221225725: 'STATUS_STACK_OVERFLOW', 3221225781: 'STATUS_DLL_NOT_FOUND', 3221225794: 'STATUS_DLL_INIT_FAILED', 3221226356: 'STATUS_HEAP_CORRUPTION', 3221226505: 'STATUS_STACK_BUFFER_OVERRUN (__fastfail / GS / CFG)', 3221226525: 'STATUS_FATAL_USER_CALLBACK_EXCEPTION', 3221226528: 'STATUS_ASSERTION_FAILURE', 3221227010: 'STATUS_FAIL_FAST_EXCEPTION'}

def _exit_status_label(value):
    if value is None:
        return 'unreadable'
    value &= 4294967295
    return '0x%08X  %s' % (value, _EXIT_STATUS_NAMES.get(value, '(unmapped NTSTATUS)'))

def _eprocess_image_name(eprocess):
    raw = _read(eprocess + _EPROCESS_26200['ImageFileName'], _EPROCESS_IMAGE_NAME_LEN)
    if not raw:
        return None
    return raw.split(b'\x00')[0].decode('latin1')

def win_proc(address=None, walk=True):
    """Name the process behind a bugcheck 0xEF (CRITICAL_PROCESS_DIED).

    With no argument it reads KiBugCheckData itself and uses Arg1.  Pass an
    address to decode any EPROCESS (or ETHREAD) by hand.
    """
    kernel_base, _ = _kernel_base()
    report = {}
    if address is None:
        bug = _bugcheck(kernel_base)
        report['bugcheck'] = bug
        code = bug.get('code')
        params = bug.get('parameters') or []
        print('bugcheck code = %s' % ('0x%X' % code if code is not None else '?'))
        for i, value in enumerate(params, start=1):
            print('  Arg%d = 0x%016X' % (i, value))
        if code != 239:
            print('NOTE: this is not 0xEF; Arg1 may not be a process object.')
        if not params:
            print('No bugcheck parameters readable.')
            return report
        address = params[0]
        arg2 = params[1] if len(params) > 1 else None
        arg3 = params[2] if len(params) > 2 else None
        if arg2 is not None:
            print('  Arg2 -> object is a %s' % ('THREAD' if arg2 else 'PROCESS'))
        if arg3 is not None and arg3 == params[0]:
            print('  Arg3 == Arg1 -> died in its own context (normal teardown path)')
        elif arg3:
            print("  Arg3 != Arg1 -> killed from another process' context; Arg3 is the killer")
    print()
    kind = _u8(address)
    if kind is None:
        print('Cannot read 0x%016X -- not mapped.' % address)
        return report
    kind &= 127
    if kind == _KOBJECT_THREAD:
        thread = address
        address = _u64(thread + _KTHREAD_PROCESS)
        print('0x%016X is an ETHREAD; its process is 0x%016X' % (thread, address or 0))
        report['ethread'] = thread
        if not address:
            return report
        kind = (_u8(address) or 0) & 127
    if kind != _KOBJECT_PROCESS:
        print('WARNING: object header type is %d, expected %d (ProcessObject). The pointer may be stale or the offsets wrong.' % (kind, _KOBJECT_PROCESS))
    name = _eprocess_image_name(address)
    pid = _u64(address + _EPROCESS_26200['UniqueProcessId'])
    flags = _u32(address + _EPROCESS_26200['Flags'])
    exit_status = _u32(address + _EPROCESS_26200['ExitStatus'])
    last_thread = _u32(address + _EPROCESS_26200['LastThreadExitStatus'])
    active = _u32(address + _EPROCESS_26200['ActiveThreads'])
    peb = _u64(address + _EPROCESS_26200['Peb'])
    report.update({'eprocess': address, 'image_name': name, 'pid': pid, 'flags': flags, 'exit_status': exit_status, 'last_thread_exit_status': last_thread, 'active_threads': active, 'peb': peb})
    print('=' * 68)
    print('  EPROCESS            0x%016X' % address)
    print('  ImageFileName       %s' % (name if name else '<unreadable>'))
    print('  UniqueProcessId     %s' % (pid if pid is not None else '?'))
    print('  ActiveThreads       %s' % (active if active is not None else '?'))
    print('  Peb                 0x%016X' % (peb or 0))
    print('  Flags               0x%08X%s' % (flags or 0, '  [BreakOnTermination SET -> critical]' if flags is not None and flags & _EPROCESS_BREAK_ON_TERMINATION else '  [BreakOnTermination CLEAR]'))
    print('  ExitStatus          %s' % _exit_status_label(exit_status))
    print('  LastThreadExitStatus %s' % _exit_status_label(last_thread))
    print('=' * 68)
    print("  ExitStatus is the 'why'.  ACCESS_VIOLATION / HEAP_CORRUPTION /")
    print('  STACK_BUFFER_OVERRUN all point at memory corruption of this')
    print("  process' address space rather than a policy or logic failure.")
    print('=' * 68)
    if walk:
        try:
            report['processes'] = win_proclist(highlight=address)
        except Exception as error:
            print('process-list walk failed: %r' % (error,))
    return report

def win_proclist(limit=400, highlight=None):
    """Walk PsActiveProcessHead and print every live process (name + PID)."""
    kernel_base, _ = _kernel_base()
    symbols = _get_symbols()
    head_rva = symbols.exact('PsActiveProcessHead')
    if head_rva is None:
        print('PsActiveProcessHead not in the symbol set; cannot walk.')
        return []
    head = kernel_base + head_rva
    link_off = _EPROCESS_26200['ActiveProcessLinks']
    out = []
    node = _u64(head)
    print()
    print('live processes (PsActiveProcessHead @ 0x%016X):' % head)
    seen = set()
    while node and node != head and (len(out) < limit) and (node not in seen):
        seen.add(node)
        eprocess = node - link_off
        name = _eprocess_image_name(eprocess)
        pid = _u64(eprocess + _EPROCESS_26200['UniqueProcessId'])
        flags = _u32(eprocess + _EPROCESS_26200['Flags']) or 0
        critical = bool(flags & _EPROCESS_BREAK_ON_TERMINATION)
        entry = {'eprocess': eprocess, 'name': name, 'pid': pid, 'critical': critical}
        out.append(entry)
        print('  %-16s pid=%-8s %s%s' % (name or '?', pid, 'EPROCESS 0x%016X' % eprocess, '  <== CRITICAL' if critical else ''))
        if highlight is not None and eprocess == highlight:
            print("      ^^^^ this is the bugcheck's Arg1 (still on the active list)")
        node = _u64(node)
    return out
_KPROCESS_DIRECTORY_TABLE_BASE = 40
_KPROCESS_ASID = 48
_KPROCESS_THREAD_LIST_HEAD = 56
_KPCR_PRCB = 2432
_KPRCB_CURRENT_THREAD = 8
_KTHREAD_STACK_LIMIT = 48
_KTHREAD_STACK_BASE = 56
_KTHREAD_KERNEL_STACK = 88
_KTHREAD_TRAP_FRAME = 136
_KTHREAD_APC_STATE_PROCESS = 176
_KTHREAD_TEB = 232
_KTHREAD_THREAD_LIST_ENTRY = 1368
_ETHREAD_CID = 1256
_ETHREAD_EXIT_STATUS = 1464
_KTRAP_FRAME = {'FaultAddress': 8, 'Spsr': 144, 'Esr': 148, 'Sp': 152, 'X0': 160, 'Lr': 312, 'Fp': 320, 'Pc': 328}
_KTRAP_FRAME_SIZE = 336
_PEB_IMAGE_BASE_ADDRESS = 16
_PEB_LDR = 24
_PEB_PROCESS_PARAMETERS = 32
_PEB_OS_BUILD_NUMBER = 288
_RTL_UPP_CURRENT_DIRECTORY = 56
_RTL_UPP_DLL_PATH = 80
_RTL_UPP_IMAGE_PATH_NAME = 96
_RTL_UPP_COMMAND_LINE = 112
_RTL_UPP_ENVIRONMENT = 128
_PEB_LDR_IN_LOAD_ORDER_MODULE_LIST = 16
_LDR_ENTRY_DLL_BASE = 48
_LDR_ENTRY_SIZE_OF_IMAGE = 64
_LDR_ENTRY_FULL_DLL_NAME = 72
_LDR_ENTRY_BASE_DLL_NAME = 88
_EPROCESS_SE_AUDIT_IMAGE_FILE_NAME = 832
_EPROCESS_VAD_ROOT = 1560
_OBJECT_NAME_INFORMATION_NAME = 0
_EPROCESS_FLAG_BITS = [(0, 'CreateReported'), (1, 'NoDebugInherit'), (2, 'ProcessExiting'), (3, 'ProcessDelete'), (4, 'ManageExecutableMemoryWrites'), (5, 'VmDeleted'), (6, 'OutswapEnabled'), (7, 'Outswapped'), (8, 'FailFastOnCommitFail'), (9, 'Wow64VaSpace4Gb'), (12, 'SetTimerResolution'), (13, 'BreakOnTermination'), (14, 'DeprioritizeViews'), (15, 'WriteWatch'), (16, 'ProcessInSession'), (17, 'OverrideAddressSpace'), (18, 'HasAddressSpace'), (19, 'LaunchPrefetched'), (21, 'VmTopDown'), (22, 'ImageNotifyDone'), (23, 'PdeUpdateNeeded'), (24, 'VdmAllowed'), (25, 'ProcessRundown'), (26, 'ProcessInserted'), (30, 'ProcessSelfDelete'), (31, 'SetTimerResolutionLink')]

def _say(text=''):
    """print() that survives the block-buffered `| tee` the launcher installs."""
    print(text)
    sys.stdout.flush()

def _eprocess_flag_names(flags):
    if flags is None:
        return '?'
    names = [name for bit, name in _EPROCESS_FLAG_BITS if flags & 1 << bit]
    names.append('AddressSpaceInitialized=%d' % (flags >> 10 & 3))
    names.append('DefaultIoPriority=%d' % (flags >> 27 & 7))
    return '|'.join(names)
_guest_dram = None

def _guest_dram_range():
    global _guest_dram
    if _guest_dram is None:
        node = hv.adt['/chosen']
        base = node.getprop('dram-base')
        size = node.getprop('dram-size')
        if base is None or size is None:
            raise RuntimeError('ADT /chosen has no dram-base/dram-size; refusing to do unbounded physical reads')
        _guest_dram = (int(base), int(base) + int(size))
    return _guest_dram

def _in_guest_dram(pa, size=1):
    low, high = _guest_dram_range()
    return pa is not None and low <= pa and (pa + size <= high)

def _read_phys(pa, size):
    if not _in_guest_dram(pa, size):
        low, high = _guest_dram_range()
        raise RuntimeError(f'physical read {pa:#x}+{size:#x} is outside guest DRAM [{low:#x},{high:#x}); refusing')
    return bytes(p.iface.readmem(pa, size))
_PTE_OUTPUT_MASK = 281474976706560
_TTBR_BADDR_MASK = 281474976710592
_TCR_TG0_4K = 0
_TCR_TG1_4K = 2
_ARM_FSC = {0: 'address size fault, level 0', 1: 'address size fault, level 1', 2: 'address size fault, level 2', 3: 'address size fault, level 3', 4: 'translation fault, level 0 (UNMAPPED)', 5: 'translation fault, level 1 (UNMAPPED)', 6: 'translation fault, level 2 (UNMAPPED)', 7: 'translation fault, level 3 (UNMAPPED)', 9: 'access flag fault, level 1', 10: 'access flag fault, level 2', 11: 'access flag fault, level 3', 13: 'permission fault, level 1', 14: 'permission fault, level 2', 15: 'permission fault, level 3', 16: 'SYNCHRONOUS EXTERNAL ABORT (not on a table walk) <== memory system said no', 17: 'synchronous tag check fault', 20: 'SYNCHRONOUS EXTERNAL ABORT ON TABLE WALK, level 0', 21: 'SYNCHRONOUS EXTERNAL ABORT ON TABLE WALK, level 1', 22: 'SYNCHRONOUS EXTERNAL ABORT ON TABLE WALK, level 2', 23: 'SYNCHRONOUS EXTERNAL ABORT ON TABLE WALK, level 3', 24: 'SYNCHRONOUS PARITY/ECC ERROR (not on a table walk) <== memory error', 28: 'synchronous parity/ECC error on table walk, level 0', 29: 'synchronous parity/ECC error on table walk, level 1', 30: 'synchronous parity/ECC error on table walk, level 2', 31: 'synchronous parity/ECC error on table walk, level 3', 33: 'alignment fault', 48: 'TLB conflict abort', 49: 'unsupported atomic hardware update fault', 52: 'IMPLEMENTATION DEFINED (Apple)', 53: 'IMPLEMENTATION DEFINED (Apple)'}
_ARM_EC = {0: 'unknown', 14: 'illegal execution state', 21: 'SVC (syscall) from AArch64', 24: 'MSR/MRS/system trap', 28: 'pointer authentication failure', 32: 'instruction abort from a lower EL', 33: 'instruction abort at the same EL', 34: 'PC alignment fault', 36: 'data abort from a lower EL', 37: 'data abort at the same EL', 38: 'SP alignment fault', 44: 'floating point exception', 48: 'breakpoint from a lower EL', 50: 'software step', 52: 'watchpoint from a lower EL', 60: 'BRK instruction'}

def _decode_esr(esr):
    """Decode an AArch64 ESR into the things that matter for this bug."""
    if esr is None:
        return {'raw': None, 'text': 'unreadable'}
    ec = esr >> 26 & 63
    iss = esr & 33554431
    out = {'raw': esr, 'ec': ec, 'ec_name': _ARM_EC.get(ec, f'EC 0x{ec:02X}'), 'iss': iss}
    if ec in (32, 33, 36, 37):
        fsc = iss & 63
        out['fsc'] = fsc
        out['fsc_name'] = _ARM_FSC.get(fsc, f'FSC 0x{fsc:02X}')
        if ec in (36, 37):
            out['write'] = bool(iss & 1 << 6)
            out['cache_maintenance'] = bool(iss & 1 << 8)
            out['external_abort_type'] = bool(iss & 1 << 9)
        out['text'] = '%s: %s%s' % (out['ec_name'], out['fsc_name'], (' [WRITE]' if out.get('write') else ' [READ]') if ec in (36, 37) else '')
    else:
        out['text'] = out['ec_name']
    return out

def _guest_translation_geometry():
    """Read the guest's TCR_EL1 and derive both halves' walk geometry."""
    tcr = int(u.mrs(TCR_EL12))
    fields = {'raw': tcr, 't0sz': tcr & 63, 't1sz': tcr >> 16 & 63, 'tg0': tcr >> 14 & 3, 'tg1': tcr >> 30 & 3, 'ips': tcr >> 32 & 7, 'ds': tcr >> 59 & 1, 'epd0': tcr >> 7 & 1, 'epd1': tcr >> 23 & 1, 'a1': tcr >> 22 & 1}
    if fields['tg0'] != _TCR_TG0_4K or fields['tg1'] != _TCR_TG1_4K:
        raise RuntimeError(f"guest is not using a 4 KiB granule (TG0={fields['tg0']} TG1={fields['tg1']}); this walker only implements 4 KiB")
    if fields['ds']:
        raise RuntimeError('TCR_EL1.DS is set (FEAT_LPA2 52-bit output); this walker only implements 48-bit output addresses')
    fields['ttbr0'] = _walk_geometry(fields['t0sz'])
    fields['ttbr1'] = _walk_geometry(fields['t1sz'])
    return fields

def _walk_geometry(tsz):
    """Initial lookup level and root-table size for a 4 KiB granule."""
    if not 16 <= tsz <= 39:
        raise RuntimeError(f'TxSZ={tsz} is outside the supported 4 KiB range')
    va_bits = 64 - tsz
    for level, low_bit in ((0, 39), (1, 30), (2, 21), (3, 12)):
        if low_bit < va_bits <= low_bit + 9:
            return {'start_level': level, 'va_bits': va_bits, 'root_entries': 1 << va_bits - low_bit, 'root_bytes': 8 << va_bits - low_bit}
    raise RuntimeError(f'cannot derive a walk geometry for TxSZ={tsz}')

def _pt_walk(root_pa, va, geometry):
    """Walk one stage-1 table by hand.  Returns (pa_or_None, steps)."""
    level = geometry['start_level']
    entries = geometry['root_entries']
    table = root_pa & _TTBR_BADDR_MASK
    steps = []
    while True:
        shift = 12 + 9 * (3 - level)
        index = va >> shift & entries - 1
        slot = table + index * 8
        step = {'level': level, 'table': table, 'index': index, 'slot': slot}
        steps.append(step)
        if not _in_guest_dram(slot, 8):
            step['note'] = 'table page is outside guest DRAM -- refusing to read'
            return (None, steps)
        descriptor = _phys64(slot)
        step['descriptor'] = descriptor
        if descriptor is None:
            step['note'] = 'descriptor unreadable'
            return (None, steps)
        if not descriptor & 1:
            step['note'] = 'INVALID -- not resident (Windows software PTE: ' + ('never committed' if descriptor == 0 else 'paged out / prototype / transition') + ')'
            return (None, steps)
        step['af'] = bool(descriptor & 1 << 10)
        if level == 3:
            if descriptor & 3 != 3:
                step['note'] = 'reserved level-3 descriptor'
                return (None, steps)
            step['note'] = 'page'
            step['ap'] = descriptor >> 6 & 3
            step['uxn'] = bool(descriptor & 1 << 54)
            step['pxn'] = bool(descriptor & 1 << 53)
            return (descriptor & _PTE_OUTPUT_MASK | va & 4095, steps)
        if descriptor & 3 == 1:
            span = 1 << shift
            step['note'] = f'block, {span >> 20} MiB'
            step['ap'] = descriptor >> 6 & 3
            step['uxn'] = bool(descriptor & 1 << 54)
            step['pxn'] = bool(descriptor & 1 << 53)
            return (descriptor & _PTE_OUTPUT_MASK & ~(span - 1) | va & span - 1, steps)
        step['note'] = 'table'
        table = descriptor & _PTE_OUTPUT_MASK
        entries = 512
        level += 1

def _process_page_tables(eprocess):
    """(user_root_pa, kernel_root_pa, asid) for one EPROCESS."""
    dtb = _u64(eprocess + _KPROCESS_DIRECTORY_TABLE_BASE)
    asid = _u32(eprocess + _KPROCESS_ASID)
    if dtb is None:
        raise RuntimeError(f'cannot read DirectoryTableBase of EPROCESS {eprocess:#x}')
    if dtb & 4095:
        raise RuntimeError(f'DirectoryTableBase {dtb:#x} is not page aligned; KxSwapProcess proves it must be a bare physical address')
    return (dtb, dtb + 2048, asid or 0)

def _translate_user(eprocess, va, geometry=None):
    geometry = geometry or _guest_translation_geometry()
    user_root, _kernel_root, _asid = _process_page_tables(eprocess)
    return _pt_walk(user_root, va, geometry['ttbr0'])

def _read_user(eprocess, va, size, geometry=None, strict=True):
    """Read `size` bytes from another process' user address space."""
    if size <= 0 or size > 1048576:
        raise RuntimeError(f'refusing a {size:#x}-byte user read')
    geometry = geometry or _guest_translation_geometry()
    out = bytearray()
    while len(out) < size:
        pa, steps = _translate_user(eprocess, va + len(out), geometry)
        if pa is None:
            if strict:
                return None
            break
        chunk = min(size - len(out), 4096 - (va + len(out) & 4095))
        try:
            out += _read_phys(pa, chunk)
        except RuntimeError:
            return None if strict else bytes(out)
    return bytes(out)

def _unicode_string_user(eprocess, address, geometry=None):
    """Decode a UNICODE_STRING that lives in another process' user space."""
    header = _read_user(eprocess, address, 16, geometry)
    if not header:
        return None
    length, maximum, _padding, buffer = struct.unpack('<HHIQ', header)
    if not buffer or length == 0 or length > maximum or (length > 8192):
        return None
    raw = _read_user(eprocess, buffer, length, geometry)
    return raw.decode('utf-16-le', errors='replace') if raw else None

def win_push(va, size, host_path, target=None):
    """Bulk-write a HOST file into a guest buffer at `va`, at proxy speed.

    THIS IS THE FAST TRANSPORT.  The vUART is a trapping stage-2 hook -- one VM
    exit per byte, measured ~94us/byte, so a 460 KB driver took ~96 seconds and
    hundreds of PowerShell round trips, each of which could drop a frame.  The
    proxy's own REQ_MEMWRITE moves 10.7 MB/s, and it is the same primitive that
    uploads the kernel at boot.

    The guest allocates and PINS the buffer and tells us its virtual address;
    we translate it here with the page-table walker that win_pt() already uses,
    then write it a page at a time (a large user buffer is virtually contiguous
    and physically scattered, so every page must be walked separately).

    Returns the number of bytes written, or None if the range is not fully
    resident -- a partial write would silently corrupt the file, so refuse.
    """
    data = open(host_path, 'rb').read()[:size]
    if not data:
        _say('win_push: nothing to send')
        return 0
    geometry = _guest_translation_geometry()
    eprocess = _resolve_process(target)
    user_root, kernel_root, asid = _process_page_tables(eprocess)
    kernel = bool(va & 1 << 63)
    root = kernel_root if kernel else user_root
    half = geometry['ttbr1'] if kernel else geometry['ttbr0']
    granule = geometry.get('page_size') or 4096
    if granule not in (4096, 16384, 65536):
        granule = 4096
    _say('win_push: %d bytes -> VA %#x in %s (pid %s), granule %#x' % (len(data), va, _eprocess_image_name(eprocess), _u64(eprocess + _EPROCESS_26200['UniqueProcessId']), granule))
    plan = []
    offset = 0
    while offset < len(data):
        page_va = va + offset & ~(granule - 1)
        page_off = va + offset - page_va
        chunk = min(granule - page_off, len(data) - offset)
        pa, _steps = _pt_walk(root, page_va, half)
        if pa is None:
            _say('win_push: VA %#x NOT RESIDENT -- refusing a partial write' % page_va)
            return None
        if not _in_guest_dram(pa + page_off):
            _say('win_push: PA %#x outside guest DRAM -- refusing' % (pa + page_off))
            return None
        plan.append((pa + page_off, offset, chunk))
        offset += chunk
    written = 0
    for pa, off, chunk in plan:
        hv.iface.writemem(pa, data[off:off + chunk])
        written += chunk
    _say('win_push: wrote %d bytes across %d pages' % (written, len(plan)))
    return written

def win_pt_selftest():
    """Prove the walker against `AT S12E1R` before trusting a foreign walk.

    Checks, in order:
      1. TCR_EL1's geometry is the 4 KiB / 47-bit-halves layout that
         KxSwapProcess' `DirectoryTableBase + 0x800` implies.
      2. The current process' KPROCESS.DirectoryTableBase reproduces the live
         TTBR0_EL1 and TTBR1_EL1 exactly, including the ASID field.
      3. A hand walk of a kernel VA through (DirectoryTableBase + 0x800)
         matches p.hv_translate() for that VA.
      4. A hand walk of a user VA (the current process' PEB) through
         DirectoryTableBase matches p.hv_translate() for that VA.

    Checks 3 and 4 also, implicitly, prove that stage 2 is identity-mapped over
    guest DRAM -- a hand walk yields a stage-1 output (an IPA) while
    p.hv_translate() runs `AT S12E1R` and yields a true PA, so agreement means
    IPA == PA.  m1n1 maps guest RAM with map_hw(start, start, ...) (hv
    __init__.py, TraceMode.OFF branch), so that is expected; if it ever stops
    being true, this test fails loudly instead of the walker returning numbers
    that are silently one translation short.
    Returns True only if every check that could run did.
    """
    report = {'checks': []}
    geometry = _guest_translation_geometry()
    _say('=' * 72)
    _say('TCR_EL1 = %#018x' % geometry['raw'])
    _say('  T0SZ=%d -> %d-bit user VA, start level %d, root table %#x bytes' % (geometry['t0sz'], geometry['ttbr0']['va_bits'], geometry['ttbr0']['start_level'], geometry['ttbr0']['root_bytes']))
    _say('  T1SZ=%d -> %d-bit kernel VA, start level %d, root table %#x bytes' % (geometry['t1sz'], geometry['ttbr1']['va_bits'], geometry['ttbr1']['start_level'], geometry['ttbr1']['root_bytes']))
    low, high = _guest_dram_range()
    _say('  guest DRAM window [%#x, %#x)' % (low, high))
    ok = True
    if geometry['ttbr0']['root_bytes'] != 2048 or geometry['ttbr1']['root_bytes'] != 2048:
        _say('  *** root tables are not 0x800 bytes, yet KxSwapProcess derives')
        _say('      TTBR1 as DirectoryTableBase+0x800.  Something is wrong: stop.')
        ok = False
    kpcr = int(hv.ctx.regs[18])
    thread = _u64(kpcr + _KPCR_PRCB + _KPRCB_CURRENT_THREAD)
    process = _u64(thread + _KTHREAD_APC_STATE_PROCESS) if thread else None
    if not _is_kernel_pointer(process):
        _say('cannot find the current EPROCESS from KPCR %#x; self-test aborted' % kpcr)
        return False
    name = _eprocess_image_name(process)
    pid = _u64(process + _EPROCESS_26200['UniqueProcessId'])
    user_root, kernel_root, asid = _process_page_tables(process)
    _say('current process: %s pid=%s EPROCESS %#018x' % (name, pid, process))
    _say('  DirectoryTableBase %#018x  Asid %#x' % (user_root, asid))
    live_ttbr0 = int(u.mrs(TTBR0_EL12))
    live_ttbr1 = int(u.mrs(TTBR1_EL12))
    want0 = user_root | asid << 48
    want1 = kernel_root | asid << 48
    _say('  TTBR0_EL1 live %#018x  derived %#018x  %s' % (live_ttbr0, want0, 'MATCH' if live_ttbr0 == want0 else 'MISMATCH'))
    _say('  TTBR1_EL1 live %#018x  derived %#018x  %s' % (live_ttbr1, want1, 'MATCH' if live_ttbr1 == want1 else 'MISMATCH'))
    ok = ok and live_ttbr0 == want0 and (live_ttbr1 == want1)
    report['checks'].append(('ttbr', live_ttbr0 == want0 and live_ttbr1 == want1))
    kernel_va = process
    hw = p.hv_translate(kernel_va, False, False)
    mine, steps = _pt_walk(kernel_root, kernel_va, geometry['ttbr1'])
    _say('  kernel VA %#018x: AT gives %#x, hand walk gives %s  %s' % (kernel_va, hw, '%#x' % mine if mine is not None else 'FAILED', 'MATCH' if mine == hw else 'MISMATCH'))
    if mine != hw:
        for step in steps:
            _say('      L%d idx %-3d slot %#x desc %s  %s' % (step['level'], step['index'], step['slot'], '%#018x' % step['descriptor'] if step.get('descriptor') is not None else '?', step.get('note', '')))
    ok = ok and mine == hw
    report['checks'].append(('kernel-va', mine == hw))
    peb = _u64(process + _EPROCESS_26200['Peb'])
    if peb:
        hw = p.hv_translate(peb, False, False)
        mine, steps = _pt_walk(user_root, peb, geometry['ttbr0'])
        _say('  user VA   %#018x (PEB): AT gives %#x, hand walk gives %s  %s' % (peb, hw, '%#x' % mine if mine is not None else 'FAILED', 'MATCH' if mine == hw else 'MISMATCH'))
        if mine != hw:
            for step in steps:
                _say('      L%d idx %-3d slot %#x desc %s  %s' % (step['level'], step['index'], step['slot'], '%#018x' % step['descriptor'] if step.get('descriptor') is not None else '?', step.get('note', '')))
        ok = ok and mine == hw
        report['checks'].append(('user-va', mine == hw))
    else:
        _say('  current process has no PEB (a system process); user check skipped')
    _say('SELF-TEST: %s' % ('PASS -- foreign walks may be trusted' if ok else 'FAIL -- do not trust win_cmdline()'))
    _say('=' * 72)
    return ok

def _resolve_process(target=None):
    """EPROCESS from an address, a PID, an image-name substring, or None."""
    if target is None:
        kpcr = int(hv.ctx.regs[18])
        thread = _u64(kpcr + _KPCR_PRCB + _KPRCB_CURRENT_THREAD)
        process = _u64(thread + _KTHREAD_APC_STATE_PROCESS) if thread else None
        if not _is_kernel_pointer(process):
            raise RuntimeError('cannot find the current EPROCESS')
        return process
    if isinstance(target, int) and _is_kernel_pointer(target):
        return target
    kernel_base, _ = _kernel_base()
    head_rva = _get_symbols().exact('PsActiveProcessHead')
    if head_rva is None:
        raise RuntimeError('PsActiveProcessHead is not in the symbol set')
    head = kernel_base + head_rva
    link = _EPROCESS_26200['ActiveProcessLinks']
    node = _u64(head)
    seen = set()
    while node and node != head and (node not in seen):
        seen.add(node)
        eprocess = node - link
        if isinstance(target, int):
            if _u64(eprocess + _EPROCESS_26200['UniqueProcessId']) == target:
                return eprocess
        else:
            name = _eprocess_image_name(eprocess) or ''
            if target.lower() in name.lower():
                return eprocess
        node = _u64(node)
    raise RuntimeError(f'no live process matches {target!r}')

def _process_image_path(eprocess):
    """Full NT image path from SeAuditProcessCreationInfo -- KERNEL memory only.

    This needs no page-table walk and survives a torn-down user address space,
    so it is the fallback whenever win_cmdline() cannot reach the PEB.
    """
    info = _u64(eprocess + _EPROCESS_SE_AUDIT_IMAGE_FILE_NAME)
    if not _is_kernel_pointer(info):
        return None
    return _unicode_string(info + _OBJECT_NAME_INFORMATION_NAME)

def win_cmdline(target=None, quiet=False):
    """Read another process' command line -- this is what names an svchost group.

    Walks EPROCESS.Peb -> PEB.ProcessParameters -> CommandLine through that
    process' OWN DirectoryTableBase, because hv.readmem() cannot see it.
    Also prints the kernel-side image path, which needs no walk at all.
    """
    geometry = _guest_translation_geometry()
    eprocess = _resolve_process(target)
    pid = _u64(eprocess + _EPROCESS_26200['UniqueProcessId'])
    name = _eprocess_image_name(eprocess)
    flags = _u32(eprocess + _EPROCESS_26200['Flags'])
    peb = _u64(eprocess + _EPROCESS_26200['Peb'])
    result = {'eprocess': eprocess, 'pid': pid, 'image_name': name, 'peb': peb, 'flags': flags, 'image_path': _process_image_path(eprocess), 'command_line': None, 'service_group': None, 'services': []}
    if not quiet:
        _say('%s pid=%s EPROCESS %#018x' % (name, pid, eprocess))
        _say('  Flags %#010x  %s' % (flags or 0, _eprocess_flag_names(flags)))
        _say('  image path (kernel-side, no walk): %s' % (result['image_path'] or '<unreadable>'))
    if flags is not None and flags & 1 << 5:
        if not quiet:
            _say('  *** EPROCESS.Flags.VmDeleted is set: the user address space is gone, the command line is unrecoverable ***')
        return result
    if not peb:
        if not quiet:
            _say('  no PEB (system/minimal process); nothing to walk')
        return result
    parameters_raw = _read_user(eprocess, peb + _PEB_PROCESS_PARAMETERS, 8, geometry)
    if not parameters_raw:
        if not quiet:
            _say('  PEB %#x is not resident; cannot read ProcessParameters' % peb)
        return result
    parameters = struct.unpack('<Q', parameters_raw)[0]
    result['process_parameters'] = parameters
    if not parameters:
        return result
    command_line = _unicode_string_user(eprocess, parameters + _RTL_UPP_COMMAND_LINE, geometry)
    image_path = _unicode_string_user(eprocess, parameters + _RTL_UPP_IMAGE_PATH_NAME, geometry)
    current_dir = _unicode_string_user(eprocess, parameters + _RTL_UPP_CURRENT_DIRECTORY, geometry)
    result['command_line'] = command_line
    result['nt_image_path_user'] = image_path
    result['current_directory'] = current_dir
    if command_line:
        match = re.search('-k\\s+(\\S+)', command_line, re.IGNORECASE)
        if match:
            result['service_group'] = match.group(1)
        match = re.search('-s\\s+(\\S+)', command_line, re.IGNORECASE)
        if match:
            result['services'] = match.group(1).split(',')
        match = re.search('-p\\s+(\\d+)', command_line)
        if match:
            result['werfault_target_pid'] = int(match.group(1))
    if not quiet:
        _say('  ImagePathName : %s' % (image_path or '<not resident>'))
        _say('  CommandLine   : %s' % (command_line or '<not resident>'))
        if result['service_group']:
            _say('  >>> svchost service group: %s' % result['service_group'])
        if result['services']:
            _say('  >>> explicit service(s) : %s' % ','.join(result['services']))
    return result

def win_usermods(target=None, limit=200, filter=None):
    """List a user process' loaded DLLs by walking PEB.Ldr in ITS address space.

    This is the second, independent way to name a svchost group: the hosted
    services' DLLs are all mapped.  It works even when the command-line buffer
    is paged out, because the loader data is touched constantly and is
    effectively always resident.
    """
    geometry = _guest_translation_geometry()
    eprocess = _resolve_process(target)
    peb = _u64(eprocess + _EPROCESS_26200['Peb'])
    if not peb:
        _say('no PEB; nothing to walk')
        return []
    raw = _read_user(eprocess, peb + _PEB_LDR, 8, geometry)
    if not raw:
        _say('PEB is not resident')
        return []
    ldr = struct.unpack('<Q', raw)[0]
    head = ldr + _PEB_LDR_IN_LOAD_ORDER_MODULE_LIST
    raw = _read_user(eprocess, head, 8, geometry)
    if not raw:
        _say('PEB_LDR_DATA is not resident')
        return []
    node = struct.unpack('<Q', raw)[0]
    seen = set()
    out = []
    _say('loaded user modules of %s pid=%s:' % (_eprocess_image_name(eprocess), _u64(eprocess + _EPROCESS_26200['UniqueProcessId'])))
    while node and node != head and (node not in seen) and (len(out) < limit):
        seen.add(node)
        entry = node
        base_name = _unicode_string_user(eprocess, entry + _LDR_ENTRY_BASE_DLL_NAME, geometry)
        base = _read_user(eprocess, entry + _LDR_ENTRY_DLL_BASE, 8, geometry)
        base = struct.unpack('<Q', base)[0] if base else None
        if base_name and (filter is None or filter.lower() in base_name.lower()):
            out.append({'name': base_name, 'base': base})
            _say('  %#018x  %s' % (base or 0, base_name))
        raw = _read_user(eprocess, node, 8, geometry)
        if not raw:
            break
        node = struct.unpack('<Q', raw)[0]
    return out
_MMVAD_SHORT_STARTING_VPN = 24
_MMVAD_SHORT_ENDING_VPN = 28
_MMVAD_SHORT_STARTING_VPN_HIGH = 32
_MMVAD_SHORT_ENDING_VPN_HIGH = 33
_MMVAD_SHORT_FLAGS = 48
_MMVAD_FLAGS_PRIVATE_MEMORY = 1 << 21
_MMVAD_SUBSECTION = 72
_MMVAD_FILE_OBJECT = 128
_SUBSECTION_CONTROL_AREA = 0
_CONTROL_AREA_FILE_POINTER = 64
_FILE_OBJECT_FILE_NAME = 88
_EX_FAST_REF_MASK = ~15

def win_vadmods(target=None, limit=512, filter=None):
    """List a process' mapped image files from the VAD tree -- kernel reads only.

    Independent of the page-table walker: if this and win_usermods() disagree,
    trust neither until the disagreement is explained.
    """
    eprocess = _resolve_process(target)
    root = _u64(eprocess + _EPROCESS_VAD_ROOT)
    if not _is_kernel_pointer(root):
        _say('VadRoot is empty (%s); the address space is gone' % root)
        return []
    pending = [root]
    seen = set()
    out = []
    _say('mapped images of %s pid=%s (VAD tree):' % (_eprocess_image_name(eprocess), _u64(eprocess + _EPROCESS_26200['UniqueProcessId'])))
    while pending and len(seen) < 8192 and (len(out) < limit):
        node = pending.pop()
        if not _is_kernel_pointer(node) or node in seen:
            continue
        seen.add(node)
        left = _u64(node + 0)
        right = _u64(node + 8)
        if _is_kernel_pointer(left):
            pending.append(left)
        if _is_kernel_pointer(right):
            pending.append(right)
        flags = _u32(node + _MMVAD_SHORT_FLAGS)
        if flags is None or flags & _MMVAD_FLAGS_PRIVATE_MEMORY:
            continue
        start_low = _u32(node + _MMVAD_SHORT_STARTING_VPN)
        end_low = _u32(node + _MMVAD_SHORT_ENDING_VPN)
        start_high = _u8(node + _MMVAD_SHORT_STARTING_VPN_HIGH) or 0
        end_high = _u8(node + _MMVAD_SHORT_ENDING_VPN_HIGH) or 0
        if start_low is None or end_low is None:
            continue
        start = (start_high << 32 | start_low) << 12
        end = ((end_high << 32 | end_low) + 1 << 12) - 1
        file_object = None
        subsection = _u64(node + _MMVAD_SUBSECTION)
        if _is_kernel_pointer(subsection):
            control = _u64(subsection + _SUBSECTION_CONTROL_AREA)
            if _is_kernel_pointer(control):
                reference = _u64(control + _CONTROL_AREA_FILE_POINTER)
                if reference:
                    candidate = reference & _EX_FAST_REF_MASK
                    if _is_kernel_pointer(candidate):
                        file_object = candidate
        if file_object is None:
            candidate = _u64(node + _MMVAD_FILE_OBJECT)
            if _is_kernel_pointer(candidate):
                file_object = candidate
        if file_object is None:
            continue
        name = _unicode_string(file_object + _FILE_OBJECT_FILE_NAME)
        if not name:
            continue
        if filter is not None and filter.lower() not in name.lower():
            continue
        out.append({'vad': node, 'start': start, 'end': end, 'name': name})
    out.sort(key=lambda item: item['start'])
    for item in out:
        _say('  %#018x-%#018x  %s' % (item['start'], item['end'], item['name']))
    return out
_SERVICE_DLL_HINTS = {'rpcss.dll': 'DcomLaunch (RPCSS)', 'umpnpmgr.dll': 'DcomLaunch (PlugPlay)  <== the PnP host', 'umpo.dll': 'DcomLaunch (Power)', 'bisrv.dll': 'DcomLaunch (BrokerInfrastructure)', 'sysmain.dll': 'LocalSystemNetworkRestricted (SysMain)', 'wcmsvc.dll': 'LocalServiceNetworkRestricted', 'iphlpsvc.dll': 'NetSvcs (IP Helper)', 'wuaueng.dll': 'netsvcs (Windows Update)', 'themeservice.dll': 'netsvcs (Themes)', 'audiosrv.dll': 'LocalServiceNetworkRestricted (Audio)', 'storsvc.dll': 'LocalSystemNetworkRestricted (StorSvc)', 'wdi.dll': 'LocalServiceNoNetwork (Diagnostics)', 'pnpapi.dll': '(PnP client -- not decisive on its own)'}

def _service_dll_evidence(names):
    """Map a list of module names or NT paths onto svchost group hints."""
    hits = set()
    for name in names:
        base = str(name or '').replace('\\', '/').rsplit('/', 1)[-1].lower()
        if base in _SERVICE_DLL_HINTS:
            hits.add(_SERVICE_DLL_HINTS[base])
    return sorted(hits)

def win_svchosts(limit=400):
    """Name every svchost group on the box, by command line and by DLL set."""
    geometry = _guest_translation_geometry()
    kernel_base, _ = _kernel_base()
    head_rva = _get_symbols().exact('PsActiveProcessHead')
    if head_rva is None:
        _say('PsActiveProcessHead is not in the symbol set')
        return []
    head = kernel_base + head_rva
    link = _EPROCESS_26200['ActiveProcessLinks']
    node = _u64(head)
    seen = set()
    out = []
    _say('=' * 72)
    _say('svchost / services command lines')
    _say('=' * 72)
    while node and node != head and (node not in seen) and (len(out) < limit):
        seen.add(node)
        eprocess = node - link
        name = (_eprocess_image_name(eprocess) or '').lower()
        if name in ('svchost.exe', 'services.exe', 'werfault.exe', 'wermgr.exe'):
            info = win_cmdline(eprocess, quiet=True)
            flags = info['flags'] or 0
            _say('  %-14s pid=%-6s %s%s' % (name, info['pid'], info['command_line'] or '<command line not resident>', '   [CRITICAL]' if flags & _EPROCESS_BREAK_ON_TERMINATION else ''))
            if info['command_line'] is None:
                try:
                    mods = win_usermods(eprocess, limit=400)
                except Exception:
                    mods = []
                hits = _service_dll_evidence((item['name'] for item in mods))
                if not hits:
                    hits = _service_dll_evidence((item['name'] for item in win_vadmods(eprocess, limit=512)))
                if hits:
                    _say('      DLL evidence: ' + '; '.join(hits))
            out.append(info)
        node = _u64(node)
    return out

def win_asids(limit=400):
    """List every live process' ASID and DirectoryTableBase, and flag collisions.

    Why this is worth a line of output on this platform specifically:
    KxSwapProcess (RVA 0x2793c0) invalidates a recycled ASID with a *PE-LOCAL*
    `tlbi aside1` and then calls KiTbSendIpiIfNecessary -> KiIpiSendRequest.
    In other words Windows ARM64 makes cross-CPU TLB/ASID coherence depend on
    IPI delivery, which on this port is a bespoke AIC/HAL-extension path with a
    documented history of dropped and replayed IPIs.  If an ASID shootdown is
    ever missed, a process runs against another process' cached translations --
    which shows up as an intermittent, load-dependent, user-mode
    STATUS_ACCESS_VIOLATION, not as a kernel bugcheck.

    Two live processes sharing a non-zero ASID with different
    DirectoryTableBases is not by itself a bug (Windows recycles ASIDs), but it
    is the precondition, and it is free to record.
    """
    kernel_base, _ = _kernel_base()
    head_rva = _get_symbols().exact('PsActiveProcessHead')
    if head_rva is None:
        _say('PsActiveProcessHead is not in the symbol set')
        return []
    head = kernel_base + head_rva
    link = _EPROCESS_26200['ActiveProcessLinks']
    node = _u64(head)
    seen = set()
    rows = []
    while node and node != head and (node not in seen) and (len(rows) < limit):
        seen.add(node)
        eprocess = node - link
        rows.append({'eprocess': eprocess, 'pid': _u64(eprocess + _EPROCESS_26200['UniqueProcessId']), 'name': _eprocess_image_name(eprocess), 'asid': _u32(eprocess + _KPROCESS_ASID), 'dtb': _u64(eprocess + _KPROCESS_DIRECTORY_TABLE_BASE)})
        node = _u64(node)
    by_asid = {}
    for row in rows:
        if row['asid']:
            by_asid.setdefault(row['asid'], []).append(row)
    collisions = {key: value for key, value in by_asid.items() if len(value) > 1}
    _say('live ASIDs: %d processes, %d distinct non-zero ASIDs' % (len(rows), len(by_asid)))
    for asid, group in sorted(collisions.items()):
        _say('  *** ASID %#x is held by %d processes:' % (asid, len(group)))
        for row in group:
            _say('        %-16s pid=%-8s DTB %#018x' % (row['name'], row['pid'], row['dtb'] or 0))
    if not collisions:
        _say('  no ASID collisions among live processes')
    return rows

def win_trap(thread=None):
    """Decode KTHREAD.TrapFrame -- the exact fault that started the teardown.

    For a user-mode access violation the interesting fields are Esr (which
    separates an ordinary unmapped-pointer bug from an EXTERNAL ABORT or an
    ECC/parity error, i.e. from a memory system or DMA problem), FaultAddress
    (FAR_EL1), and Pc/Lr.  If the thread has already re-entered the kernel via
    the NtRaiseException second-chance syscall, this frame is the SYSCALL frame
    instead; in that case X0 points at the user EXCEPTION_RECORD and X1 at the
    user CONTEXT, both of which win_exception_record() will pick up.
    """
    if thread is None:
        kpcr = int(hv.ctx.regs[18])
        thread = _u64(kpcr + _KPCR_PRCB + _KPRCB_CURRENT_THREAD)
    if not _is_kernel_pointer(thread):
        _say('no current KTHREAD')
        return None
    frame = _u64(thread + _KTHREAD_TRAP_FRAME)
    tid = _u64(thread + _ETHREAD_CID + 8)
    _say('KTHREAD %#018x tid=%s TrapFrame %#018x' % (thread, tid, frame or 0))
    if not _is_kernel_pointer(frame):
        _say('  no trap frame (thread never left the kernel, or it was reset)')
        return None
    raw = _read(frame, _KTRAP_FRAME_SIZE)
    if not raw or len(raw) != _KTRAP_FRAME_SIZE:
        _say('  trap frame is not readable')
        return None

    def q(offset):
        return struct.unpack_from('<Q', raw, offset)[0]

    def dw(offset):
        return struct.unpack_from('<I', raw, offset)[0]
    esr = _decode_esr(dw(_KTRAP_FRAME['Esr']))
    out = {'thread': thread, 'tid': tid, 'trap_frame': frame, 'fault_address': q(_KTRAP_FRAME['FaultAddress']), 'spsr': dw(_KTRAP_FRAME['Spsr']), 'esr': esr, 'sp': q(_KTRAP_FRAME['Sp']), 'pc': q(_KTRAP_FRAME['Pc']), 'lr': q(_KTRAP_FRAME['Lr']), 'fp': q(_KTRAP_FRAME['Fp']), 'x': [q(_KTRAP_FRAME['X0'] + 8 * i) for i in range(19)]}
    el = out['spsr'] >> 2 & 3
    _say('  SPSR %#010x (came from EL%d)  ESR %#010x' % (out['spsr'], el, esr['raw']))
    _say('  ESR decode: %s' % esr['text'])
    _say('  FaultAddress/FAR %#018x' % out['fault_address'])
    _say('  PC %#018x  LR %#018x  SP %#018x  FP %#018x' % (out['pc'], out['lr'], out['sp'], out['fp']))
    for index in range(0, 19, 4):
        _say('  ' + '  '.join(('x%-2d=%#018x' % (index + k, out['x'][index + k]) for k in range(4) if index + k < 19)))
    if esr.get('ec') == 21:
        _say('  (this is an SVC frame: the thread re-entered the kernel via a')
        _say('   syscall, so FaultAddress is NOT a fault address here.  If the')
        _say('   syscall was NtRaiseException, x0 = user EXCEPTION_RECORD*,')
        _say('   x1 = user CONTEXT*, x2 = FirstChance.)')
    return out

def win_exception_record(thread=None, limit=12):
    """Find kernel-resident EXCEPTION_RECORDs on a thread's kernel stack.

    KiDispatchException copies the user EXCEPTION_RECORD into kernel memory
    before it decides to kill the process, so on a second-chance user AV the
    record -- with ExceptionAddress and, for 0xC0000005, ExceptionInformation[0]
    (0 read / 1 write / 8 DEP) and ExceptionInformation[1] (the faulting VA) --
    is still sitting on the stack of the thread that is about to bugcheck.
    No page-table walk is needed for this.
    """
    kernel_base, _ = _kernel_base()
    modules = _loaded_modules(kernel_base)
    if thread is None:
        kpcr = int(hv.ctx.regs[18])
        thread = _u64(kpcr + _KPCR_PRCB + _KPRCB_CURRENT_THREAD)
    if not _is_kernel_pointer(thread):
        _say('no current KTHREAD')
        return []
    base = _u64(thread + _KTHREAD_STACK_BASE)
    limit_va = _u64(thread + _KTHREAD_STACK_LIMIT)
    sp = int(hv.ctx.sp[1])
    low = sp if limit_va and limit_va <= sp < base else limit_va
    if not (_is_kernel_pointer(base) and _is_kernel_pointer(low) and (low < base)):
        _say('cannot bound the kernel stack (base %s limit %s)' % (base, limit_va))
        return []
    span = min(base - low, 32768)
    raw = _read(low, span)
    if not raw:
        _say('kernel stack is not readable')
        return []
    found = []
    for offset in range(0, len(raw) - 152, 8):
        code, flags = struct.unpack_from('<Ii', raw, offset)
        if code == 0 or code & 4026531840 not in (3221225472, 2147483648, 1073741824):
            continue
        nested, address, count = struct.unpack_from('<QQI', raw, offset + 8)
        if count > 15:
            continue
        if not (address and address >> 63 == 0 and (address < 1 << 47)) and (not _is_kernel_pointer(address)):
            continue
        parameters = list(struct.unpack_from('<%dQ' % max(count, 1), raw, offset + 32))[:count]
        found.append({'stack_address': low + offset, 'code': code & 4294967295, 'flags': flags, 'nested': nested, 'exception_address': address, 'parameters': parameters})
        if len(found) >= limit:
            break
    _say('EXCEPTION_RECORD candidates on the kernel stack of KTHREAD %#x:' % thread)
    for item in found:
        _say('  @%#018x  code=%s' % (item['stack_address'], _exit_status_label(item['code'])))
        _say('      ExceptionAddress %#018x %s' % (item['exception_address'], _symbolize(item['exception_address'], kernel_base, modules) or '(user mode)'))
        if item['code'] == 3221225477 and len(item['parameters']) >= 2:
            kind = {0: 'READ', 1: 'WRITE', 8: 'DEP/EXECUTE'}.get(item['parameters'][0], str(item['parameters'][0]))
            _say('      access violation: %s at %#018x' % (kind, item['parameters'][1]))
        elif item['parameters']:
            _say('      parameters: ' + ' '.join(('%#x' % v for v in item['parameters'])))
    if not found:
        _say('  none found (the stack may have been unwound, or the record lives')
        _say('   only in user memory -- try win_trap() and walk x0 with win_pt())')
    return found

def _find_cpu_running_process(eprocess):
    """Which stopped vCPU had `eprocess` current?  That is the crashing CPU."""
    original = hv.ctx.cpu_id
    hits = []
    try:
        for cpu in sorted((int(item.cpu_id) for item in hv.adt['/cpus'])):
            try:
                hv.cpu(cpu)
            except Exception:
                continue
            kpcr = int(hv.ctx.regs[18])
            thread = _u64(kpcr + _KPCR_PRCB + _KPRCB_CURRENT_THREAD)
            if not _is_kernel_pointer(thread):
                continue
            process = _u64(thread + _KTHREAD_APC_STATE_PROCESS)
            if process == eprocess:
                hits.append((cpu, thread))
    finally:
        hv.cpu(original)
    return hits

def win_ef(save=True):
    """One-shot CRITICAL_PROCESS_DIED (0xEF) forensics at a held guest.

    Order matters: every step below is cheap and side-effect free, and each one
    narrows the next.  Run this FIRST at the hold, before anything that resumes
    or perturbs the guest.
    """
    kernel_base, _ = _kernel_base()
    modules = _loaded_modules(kernel_base)
    report = {'kernel_base': kernel_base}
    _say('=' * 72)
    _say('SECTION 1/7  bugcheck record')
    _say('=' * 72)
    bug = _bugcheck(kernel_base)
    report['bugcheck'] = bug
    params = bug.get('parameters') or []
    _say('KiBugCheckActive=%s code=%s' % (bug.get('active'), '0x%X' % bug['code'] if bug.get('code') is not None else '?'))
    for index, value in enumerate(params, start=1):
        _say('  Arg%d = %#018x' % (index, value))
    if bug.get('code') != 239:
        _say('NOT a 0xEF; the rest of this report assumes Arg1 is an EPROCESS.')
    if not params:
        return report
    victim = params[0]
    killer = params[2] if len(params) > 2 else None
    is_thread = params[1] if len(params) > 1 else None
    _say('  Arg2=%s -> the object is a %s' % (is_thread, 'THREAD' if is_thread else 'PROCESS'))
    if killer == victim:
        _say('  Arg3 == Arg1 -> killed from ITS OWN context (PspCatchCriticalBreak reads Arg3 out of KPCR.Prcb.CurrentThread)')
    elif killer:
        _say('  Arg3 != Arg1 -> some OTHER process asked for the kill; Arg3 is it')
    _say('')
    _say('=' * 72)
    _say('SECTION 2/7  the dead process')
    _say('=' * 72)
    report['victim'] = win_proc(address=victim, walk=False)
    flags = report['victim'].get('flags')
    _say('  Flags decode: %s' % _eprocess_flag_names(flags))
    active = report['victim'].get('active_threads')
    if flags is not None:
        if flags & 1 << 3 and (not flags & 1 << 2):
            _say('  >>> ProcessDelete set, ProcessExiting clear: the kill came in')
            _say('      through NtTerminateProcess -> PspTerminateProcess, and')
            _say('      PspTerminateAllThreads bugchecked before touching a thread.')
        if flags & 1 << 5:
            _say('  >>> VmDeleted: the address space is already gone; no user reads.')
    if active:
        _say('  >>> ActiveThreads=%d (non-zero) rules out the PspExitLastThread' % active)
        _say("      'Critical process exited' path; this is the terminate path.")
    if killer and killer != victim:
        _say('')
        _say('the killer:')
        report['killer'] = win_proc(address=killer, walk=False)
    _say('')
    _say('=' * 72)
    _say('SECTION 3/7  page-table walker self-test')
    _say('=' * 72)
    try:
        report['pt_selftest'] = win_pt_selftest()
    except Exception as error:
        _say('self-test failed: %r' % (error,))
        report['pt_selftest'] = False
    _say('')
    _say('=' * 72)
    _say('SECTION 4/7  WHICH service group -- command line + DLL set')
    _say('=' * 72)
    try:
        report['victim_cmdline'] = win_cmdline(victim)
    except Exception as error:
        _say('command line unavailable: %r' % (error,))
    modules_seen = []
    try:
        mods = win_usermods(victim, limit=400)
        report['victim_modules'] = mods
        modules_seen += [item['name'] for item in mods]
    except Exception as error:
        _say('PEB module walk unavailable: %r' % (error,))
    try:
        vads = win_vadmods(victim, limit=512)
        report['victim_vad_images'] = vads
        modules_seen += [item['name'] for item in vads]
    except Exception as error:
        _say('VAD image walk unavailable: %r' % (error,))
    hits = _service_dll_evidence(modules_seen)
    if hits:
        _say('  >>> service DLL evidence: ' + '; '.join(hits))
    _say('')
    _say('=' * 72)
    _say('SECTION 5/7  the faulting thread and the fault itself')
    _say('=' * 72)
    cpus = _find_cpu_running_process(victim)
    report['cpus_running_victim'] = [{'cpu': cpu, 'thread': thread} for cpu, thread in cpus]
    if not cpus:
        _say('no stopped vCPU still has that process current; the fault context')
        _say('is gone.  Fall back to win_threads()/win_snap().')
    original = hv.ctx.cpu_id
    try:
        for cpu, thread in cpus:
            hv.cpu(cpu)
            _say('--- cpu%d, KTHREAD %#018x' % (cpu, thread))
            _say('  PC %#018x %s' % (int(hv.ctx.elr), _symbolize(int(hv.ctx.elr), kernel_base, modules) or ''))
            try:
                report.setdefault('traps', []).append(win_trap(thread))
            except Exception as error:
                _say('  trap frame unavailable: %r' % (error,))
            try:
                report.setdefault('exception_records', []).append(win_exception_record(thread))
            except Exception as error:
                _say('  exception record scan failed: %r' % (error,))
    finally:
        hv.cpu(original)
    _say('')
    _say('=' * 72)
    _say('SECTION 5b/7  ASID map (stale-shootdown precondition)')
    _say('=' * 72)
    try:
        report['asids'] = win_asids()
    except Exception as error:
        _say('ASID sweep failed: %r' % (error,))
    _say('')
    _say('=' * 72)
    _say('SECTION 6/7  WerFault -- its command line names the crashing PID/TID')
    _say('=' * 72)
    try:
        report['werfault'] = win_svchosts()
    except Exception as error:
        _say('svchost sweep failed: %r' % (error,))
    _say('')
    _say('=' * 72)
    _say('SECTION 7/7  full process list')
    _say('=' * 72)
    report['processes'] = win_proclist(highlight=victim)
    if save:
        _OUT.mkdir(parents=True, exist_ok=True)
        stamp = _datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        path = _OUT / f'{stamp}-critical-process-died.json'
        path.write_text(json.dumps(report, indent=2, default=str) + '\n')
        _say('\nsaved: %s' % path)
        report['path'] = str(path)
    return report
