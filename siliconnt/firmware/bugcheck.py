# SPDX-License-Identifier: GPL-2.0-or-later
"""What the Windows kernel recorded of a bug check, read from the memory of the stopped guest.

Without a kernel debugger nothing leaves the machine when Windows stops with a bug check:
the stop code is on the screen, the four parameters are not (R17, R24 of SiliconNT docs/lab).
They are in the kernel's memory. KeBugCheck2 stores the code and the parameters in
KiBugCheckData, five 64-bit values, the first time it is called (ntoskrnl.exe
10.0.26300.9457, KeBugCheck2+0xa4 .. +0xf0). Until then they are 0.

run_firmware.py calls report() when the guest has stopped, before it leaves the guest.
report() needs three registers of the guest and a function that reads physical memory:

  - VBAR_EL1 points into the kernel while Windows runs. The kernel has several tables of
    vectors and takes the one that suits the machine, so where in the kernel is not known:
    its first page is looked for from there downwards (find_kernel()).
  - TTBR1_EL1 and TCR_EL1 give the stage 1 tables of the kernel's half of the address
    space. They are walked here, in software, so that it does not matter whether the guest
    was stopped in EL1 or in EL0. Only the 4 KB granule with up to 48 bits is known, which
    is what this kernel uses (Arm ARM DDI 0487 M.d, D8.2.8 and D8.3: tables D8-16 to D8-18).
  - Stage 2 maps the guest's RAM to itself with both loaders (HV.pt_update() and
    selfboot_map()), so what stage 1 gives is an address to read at. Nothing outside the
    guest's RAM is read: not a table and not a page.

What is written to the directory: bugcheck.json with everything found, and the memory of the
kernel image, of every module a parameter points into, and of two pages at a parameter that
points into no module. Those files are memory of Windows: they belong where the Windows
binaries are kept, not into a repository.

The variables are looked up by name in the kernel's export table, in memory, so no address
here is of one build. The fields of _KLDR_DATA_TABLE_ENTRY are from the type records of
ntkrnlmp.pdb (10.0.26300.9457), those of the PE headers and of the export table from
Microsoft's "PE Format".
"""
import json, pathlib, re, struct, time

KERNEL_NAME = b"ntoskrnl.exe\0"
# _KLDR_DATA_TABLE_ENTRY: InLoadOrderLinks at 0
LDR_DLL_BASE = 0x30
LDR_SIZE_OF_IMAGE = 0x40
LDR_BASE_DLL_NAME = 0x58

PAGE = 0x1000
# The output address of a descriptor without FEAT_LPA2: bits 47:12
OA = 0x0000fffffffff000
# Physical memory is read in pieces of at most this. ProxyUtils fetches the device tree of
# the M4, 0x84000 bytes, in one piece.
RUN = 1 << 19
MAX_MODULES = 1024
MAX_MODULE_SIZE = 64 << 20
MAX_NAME = 512

class Problem(Exception):
    """Something that keeps a step from being done; the text says what."""

class Unreadable(Problem):
    """An address of the guest that its tables do not map to its RAM."""

class GuestMemory:
    """The kernel's half of the guest's address space, by its stage 1 tables."""
    def __init__(self, read_phys, ttbr1, tcr, ram):
        t1sz = tcr >> 16 & 0x3f
        if tcr >> 30 & 3 != 2:
            raise Problem(f"TCR_EL1 0x{tcr:x}: TTBR1's granule is not 4 KB")
        if tcr >> 59 & 1:
            raise Problem(f"TCR_EL1 0x{tcr:x}: 52-bit addresses (DS = 1)")
        if not 16 <= t1sz <= 39:
            raise Problem(f"TCR_EL1 0x{tcr:x}: T1SZ = {t1sz}, not one of 16 .. 39")
        self.read_phys = read_phys
        self.ram_base, self.ram_top = ram
        self.bits = 64 - t1sz
        # Each level resolves 9 bits, the first one what is left over (table D8-18)
        self.first = 4 - -(-(self.bits - 12) // 9)
        # The first table has as many entries as it resolves bits, and TTBR1_EL1 holds its
        # address down to the bit that its size leaves (table D8-10): a table of 256 entries
        # is half a page and may start in the middle of one. Windows has TTBR0's table in
        # the first half of a page and TTBR1's in the second.
        size = 8 << self.bits - (12 + 9 * (3 - self.first))
        self.root = ttbr1 & (1 << 48) - 1 & ~(size - 1)
        self.tables = {}

    def in_ram(self, pa, size=1):
        return self.ram_base <= pa and pa + size <= self.ram_top

    def entry(self, table, index):
        """A descriptor, or None if the table is not in the guest's RAM. Tables are read and
        kept a page at a time; all but the first start at a page."""
        page = table & ~(PAGE - 1)
        if page not in self.tables:
            if not self.in_ram(page, PAGE):
                return None
            self.tables[page] = self.read_phys(page, PAGE)
        return struct.unpack_from("<Q", self.tables[page], (table & PAGE - 1) + index * 8)[0]

    def translate(self, va):
        """The address in the guest's RAM, or None."""
        if va >> self.bits != (1 << (64 - self.bits)) - 1:
            return None
        table = self.root
        for level in range(self.first, 4):
            shift = 12 + 9 * (3 - level)
            desc = self.entry(table, (va & (1 << self.bits) - 1) >> shift & 0x1ff)
            if desc is None or not desc & 1:
                return None
            if level < 3 and desc & 2:
                table = desc & OA
                continue
            # A block at level 1 or 2, a page at level 3; bit 1 of a page descriptor is 1
            if level == 0 or (level == 3 and not desc & 2):
                return None
            pa = desc & OA & ~((1 << shift) - 1) | va & (1 << shift) - 1
            return pa if self.in_ram(pa) else None

    def read(self, va, size):
        data = b""
        while size:
            pa = self.translate(va)
            if pa is None:
                raise Unreadable(f"0x{va:x} is not in the guest's memory")
            n = min(size, PAGE - (va & PAGE - 1))
            data += self.read_phys(pa, n)
            va += n
            size -= n
        return data

    def read_image(self, va, size):
        """The pages from va on, whole. Returns the bytes, zeros where nothing is mapped, and
        the ranges that are not mapped, as offsets."""
        assert va % PAGE == 0 and size % PAGE == 0
        data = bytearray(size)
        missing = []
        runs = []   # (offset, address, size): pages that follow each other in physical memory
        for off in range(0, size, PAGE):
            pa = self.translate(va + off)
            if pa is None:
                if missing and missing[-1][1] == off:
                    missing[-1][1] = off + PAGE
                else:
                    missing.append([off, off + PAGE])
            elif runs and runs[-1][0] + runs[-1][2] == off and runs[-1][1] + runs[-1][2] == pa \
                    and runs[-1][2] < RUN:
                runs[-1][2] += PAGE
            else:
                runs.append([off, pa, PAGE])
        for off, pa, length in runs:
            data[off:off + length] = self.read_phys(pa, length)
        return bytes(data), missing

def file_name(what):
    return re.sub(r"[^A-Za-z0-9._-]", "_", what) + ".mem"

def find_kernel(mem, vbar):
    """The kernel: the image that has vbar in it and calls itself ntoskrnl.exe in its export
    table. The first PE header below vbar need not be the kernel's. Its image is mapped in
    blocks of 2 MB, so pages of its discardable sections are still seen in it when Windows
    uses them for something else, and some hold headers of other files (R105, start 15)."""
    for base in range(vbar & ~(PAGE - 1), vbar - MAX_MODULE_SIZE, -PAGE):
        if mem.translate(base) is None:
            continue
        header = mem.read(base, PAGE)
        pe, = struct.unpack_from("<I", header, 0x3c)
        if header[:2] != b"MZ" or pe > PAGE - 0x90 or header[pe:pe + 4] != b"PE\0\0":
            continue
        stamp, = struct.unpack_from("<I", header, pe + 8)
        size, = struct.unpack_from("<I", header, pe + 24 + 56)
        exports, exports_size = struct.unpack_from("<II", header, pe + 24 + 112)
        if vbar >= base + size:
            continue
        try:
            name, = struct.unpack("<I", mem.read(base + exports + 12, 4))
            if mem.read(base + name, len(KERNEL_NAME)) != KERNEL_NAME:
                continue
        except Unreadable:
            continue
        return {"base": base, "size": size, "time_date_stamp": stamp,
                "exports": base + exports, "exports_size": exports_size}
    raise Problem(f"no ntoskrnl.exe around VBAR_EL1 0x{vbar:x}")

def exported_names(mem, kernel):
    """The address of everything the kernel exports by name."""
    data = mem.read(kernel["exports"], kernel["exports_size"])
    # The directory holds RVAs; the tables and the names are in the same piece of the image
    rva = kernel["exports"] - kernel["base"]
    count, functions, names, ordinals = struct.unpack_from("<4I", data, 24)
    result = {}
    for i in range(count):
        name, = struct.unpack_from("<I", data, names - rva + 4 * i)
        index, = struct.unpack_from("<H", data, ordinals - rva + 2 * i)
        function, = struct.unpack_from("<I", data, functions - rva + 4 * index)
        text = data[name - rva:data.index(b"\0", name - rva)].decode()
        result[text] = kernel["base"] + function
    return result

def loaded_modules(mem, head):
    """PsLoadedModuleList, as far as it can be followed. Returns the modules and, if the
    list did not end at its head, why."""
    modules = []
    seen = {head}
    entry, = struct.unpack("<Q", mem.read(head, 8))
    while entry != head:
        if entry in seen or len(modules) == MAX_MODULES:
            return modules, f"the module list does not come back to its head after {len(modules)} entries"
        seen.add(entry)
        try:
            base, = struct.unpack("<Q", mem.read(entry + LDR_DLL_BASE, 8))
            size, = struct.unpack("<I", mem.read(entry + LDR_SIZE_OF_IMAGE, 4))
            length, _, _, buffer = struct.unpack("<HHIQ", mem.read(entry + LDR_BASE_DLL_NAME, 16))
            try:
                name = mem.read(buffer, min(length, MAX_NAME)).decode("utf-16-le", "replace")
            except Unreadable:
                name = f"module-at-0x{base:x}"
            modules.append({"base": base, "size": size, "name": name})
            entry, = struct.unpack("<Q", mem.read(entry, 8))
        except Unreadable as e:
            return modules, f"the module list ends at an entry that cannot be read: {e}"
    return modules, None

def report(read_phys, regs, ram, out_dir, say=print):
    """Looks, prints what it finds with say(), writes the files to out_dir and returns what
    is in bugcheck.json. regs: VBAR_EL1, TTBR1_EL1 and TCR_EL1 of the guest. ram: the first
    address of the guest's RAM and the one after its last. A step that fails is said and
    listed under "problems"; the steps after it are still tried."""
    out_dir = pathlib.Path(out_dir)
    result = {"registers": dict(regs), "kernel": None, "debugger": None, "bugcheck": None,
              "modules": [], "dumps": [], "problems": []}

    def problem(text):
        result["problems"].append(text)
        say(f"PROBLEM: {text}")

    def dump(mem, what, base, size):
        started = time.monotonic()
        try:
            data, missing = mem.read_image(base, size)
        except Exception as e:
            problem(f"the memory of {what} was not read ({type(e).__name__}: {e})")
            return
        name = file_name(what)
        (out_dir / name).write_bytes(data)
        result["dumps"].append({"what": what, "base": base, "size": size, "file": name,
                                "missing": missing})
        absent = sum(end - start for start, end in missing)
        say(f"{what}: 0x{size:x} bytes at 0x{base:x} written to {out_dir / name} in "
            f"{time.monotonic() - started:.1f} s; 0x{absent:x} of them are not in memory "
            "(zeros in the file)")

    def look():
        say("==== what Windows recorded of a bug check ====")
        vbar = regs["VBAR_EL1"]
        # The kernel is in TTBR1's half
        if not vbar >> 63:
            say(f"VBAR_EL1 is 0x{vbar:x}: the guest is not in the Windows kernel. "
                "Nothing was read.")
            return
        try:
            mem = GuestMemory(read_phys, regs["TTBR1_EL1"], regs["TCR_EL1"], ram)
        except Problem as e:
            problem(f"the guest's tables cannot be walked: {e}")
            return

        try:
            kernel = find_kernel(mem, vbar)
            exported = exported_names(mem, kernel)
            number, = struct.unpack("<I", mem.read(exported["NtBuildNumber"], 4))
        except Problem as e:
            problem(f"the kernel and its export table were not read: {e}")
            return
        base = kernel["base"]
        # The build is the lower half. One file can give two: 10.0.26300.9457 gives 26100 in
        # WinPE and 26300 when installed. TimeDateStamp and SizeOfImage are of the file.
        build = number & 0xffff
        result["kernel"] = {"base": base, "size": kernel["size"], "build": build,
                            "time_date_stamp": kernel["time_date_stamp"]}
        say(f"Windows kernel at 0x{base:x}: NtBuildNumber {build}, TimeDateStamp "
            f"0x{kernel['time_date_stamp']:x}, SizeOfImage 0x{kernel['size']:x}; "
            f"VBAR_EL1 is at +0x{vbar - base:x}")

        try:
            result["debugger"] = {name: mem.read(exported[name], 1)[0]
                                  for name in ("KdDebuggerEnabled", "KdDebuggerNotPresent")}
            say(", ".join(f"{name} = {value}" for name, value in result["debugger"].items()))
        except Unreadable as e:
            problem(f"the debugger variables were not read: {e}")

        try:
            modules, why = loaded_modules(mem, exported["PsLoadedModuleList"])
        except Unreadable as e:
            modules, why = [], f"the module list was not read: {e}"
        result["modules"] = modules
        if why:
            problem(why)
        say(f"Loaded modules: {len(modules)}")

        def module_of(address):
            for module in modules:
                if module["base"] <= address < module["base"] + module["size"]:
                    return module
            if base <= address < base + kernel["size"]:
                return {"base": base, "size": kernel["size"], "name": "ntoskrnl.exe"}
            return None

        try:
            data = struct.unpack("<5Q", mem.read(exported["KiBugCheckData"], 40))
        except Unreadable as e:
            problem(f"the bug check variables were not read: {e}")
            return
        if not data[0]:
            say("No bug check recorded: the stop code in KiBugCheckData is 0")
            return
        result["bugcheck"] = {"code": data[0], "parameters": list(data[1:])}
        say(f"Bug check 0x{data[0]:x}")
        for i, value in enumerate(data[1:], 1):
            module = module_of(value)
            where = f"  ({module['name']} + 0x{value - module['base']:x})" if module else ""
            say(f"  parameter {i} = 0x{value:x}{where}")

        # The parameters are out. Now the memory they may be about, the kernel's first.
        out_dir.mkdir(parents=True, exist_ok=True)
        dump(mem, "ntoskrnl.exe", base, kernel["size"])
        done = {base}
        for i, value in enumerate(data[1:], 1):
            module = module_of(value)
            if module:
                if module["base"] in done:
                    continue
                done.add(module["base"])
                size = -(-module["size"] // PAGE) * PAGE
                if module["base"] % PAGE or not 0 < size <= MAX_MODULE_SIZE:
                    problem(f"the memory of {module['name']} was not read: 0x{module['size']:x} "
                            f"bytes at 0x{module['base']:x}")
                    continue
                dump(mem, module["name"], module["base"], size)
            elif mem.translate(value) is not None:
                dump(mem, f"parameter {i}", value & ~(PAGE - 1), 2 * PAGE)

    try:
        look()
    except Exception as e:
        problem(f"stopped looking: {type(e).__name__}: {e}")
    try:
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "bugcheck.json").write_text(json.dumps(result, indent=1) + "\n")
    except OSError as e:
        problem(f"bugcheck.json was not written: {e}")
    return result
