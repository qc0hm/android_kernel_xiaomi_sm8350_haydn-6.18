#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and verify the Haydn v3 boot pair. No device access or flashing."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import tempfile


PAGE = 4096
MODULE_DIR = 'lib/modules/6.18'
# Fixed, previously verified, unpatched Haydn inputs. Preserve AVB properties and DTB.
BASES = {
    # KernelSU-patched boot: the ramdisk carries init/init.real, kernelsu.ko
    # and ksu_config (bundled=1), so every build keeps KernelSU without
    # re-flashing an AnyKernel3 zip.
    'boot': 'f0b56858687b70882c6fdbe236b0633e5557f058aefebf941895ba7134fc86f2',
    'vendor_boot': 'c97199e8945b2f0f77c0b225f7b787c1a44229d559bdbb8e9cc415bb3987c948',
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def run(*args):
    return subprocess.check_output(args, text=True, env={**os.environ, 'LC_ALL': 'C'}).strip()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def align(size, boundary=PAGE):
    return (size + boundary - 1) // boundary * boundary


def records(raw):
    """Read newc without extracting paths or rewriting existing metadata."""
    files, offset, inode = {}, 0, 0
    while offset + 110 <= len(raw):
        start = offset
        require(raw[start:start+6] == b'070701', 'bad newc header')
        fields = [int(raw[i:i+8], 16) for i in range(start + 6, start + 110, 8)]
        inode = max(inode, fields[0])
        end = start + 110 + fields[11]
        path = raw[start + 110:end]
        require(path.endswith(b'\0') and b'\0' not in path[:-1], 'bad newc name')
        name = path[:-1].decode()
        begin = align(end, 4)
        offset = align(begin + fields[6], 4)
        require(offset <= len(raw), 'truncated newc record')
        if name == 'TRAILER!!!':
            require(not fields[6] and not any(raw[offset:]), 'unexpected newc suffix')
            return files, start, raw[start:offset], inode
        name = str(Path(name))
        require(not name.startswith('/') and '..' not in Path(name).parts and name not in files,
                f'unsafe or duplicate path: {name}')
        files[name] = memoryview(raw)[begin:begin+fields[6]]
    raise ValueError('missing newc trailer')


def record(name, inode, data=None):
    name = name.encode() + b'\0'
    directory = data is None
    mode = stat.S_IFDIR | 0o755 if directory else stat.S_IFREG | 0o644
    data = data or b''
    fields = [inode, mode, 0, 0, 2 if directory else 1, 0, len(data), 0, 0, 0, 0, len(name), 0]
    header = b'070701' + b''.join(f'{v:08x}'.encode() for v in fields) + name
    return header + bytes(-len(header) % 4) + data + bytes(-len(data) % 4)



def replace_record_data(raw, target, data):
    out = bytearray()
    offset = 0
    found = False
    while offset + 110 <= len(raw):
        start = offset
        require(raw[start:start+6] == b"070701", "bad newc header")
        fields = [int(raw[i:i+8], 16) for i in range(start + 6, start + 110, 8)]
        end = start + 110 + fields[11]
        name = raw[start + 110:end]
        require(name.endswith(b"\0") and b"\0" not in name[:-1], "bad newc name")
        nm = name[:-1].decode()
        begin = align(end, 4)
        offset = align(begin + fields[6], 4)
        require(offset <= len(raw), "truncated newc record")
        if nm == "TRAILER!!!":
            out.extend(raw[start:offset])
            require(found, f"missing ramdisk entry: {target}")
            return bytes(out)
        if nm == target:
            fields[6] = len(data)
            header = b"070701" + b"".join(f"{v:08x}".encode() for v in fields) + name
            out.extend(header + bytes(-len(header) % 4) + data + bytes(-len(data) % 4))
            found = True
        else:
            out.extend(raw[start:offset])
    raise ValueError("missing newc trailer")

# 5.4-era leftovers at the top of the vendor ramdisk: the old msm_drm.ko and
# its module metadata.  The 6.18 modules live in lib/modules/6.18/.
STALE_5_4 = frozenset((
    'lib/modules/msm_drm.ko',
    'lib/modules/modules.alias',
    'lib/modules/modules.dep',
    'lib/modules/modules.load',
    'lib/modules/modules.softdep',
))


def strip_records(raw, prefix):
    """Drop every newc entry at or below prefix (the stale 5.4 modules)."""
    out, offset, dropped = bytearray(), 0, 0
    while offset + 110 <= len(raw):
        start = offset
        require(raw[start:start+6] == b'070701', 'bad newc header')
        fields = [int(raw[i:i+8], 16) for i in range(start + 6, start + 110, 8)]
        end = start + 110 + fields[11]
        path = raw[start + 110:end]
        require(path.endswith(b'\0') and b'\0' not in path[:-1], 'bad newc name')
        name = path[:-1].decode()
        begin = align(end, 4)
        offset = align(begin + fields[6], 4)
        require(offset <= len(raw), 'truncated newc record')
        if name == 'TRAILER!!!':
            out.extend(raw[start:offset])
            return bytes(out), dropped
        if name == prefix or name.startswith(prefix + '/') or name in STALE_5_4:
            dropped += 1
            continue
        out.extend(raw[start:offset])
    raise ValueError('missing newc trailer')


def vendor_archive(ramdisk, modules):
    raw, dropped = strip_records(gzip.decompress(ramdisk), 'lib/modules/5.4-gki')
    print(f'dropped {dropped} stale 5.4 module records')
    entries, pos, trailer, inode = records(raw)
    require('lib/modules' in entries and MODULE_DIR not in entries, 'unexpected vendor layout')
    result = bytearray(raw[:pos])
    result.extend(record(MODULE_DIR, inode + 1))
    for i, path in enumerate(sorted(modules.iterdir()), 2):
        result.extend(record(f'{MODULE_DIR}/{path.name}', inode+i, path.read_bytes()))
    result.extend(trailer)
    result.extend(bytes(-len(result) % 512))
    actual, *_ = records(result)
    require(result.startswith(raw[:pos]), 'existing vendor records changed')
    for path in modules.iterdir():
        require(actual[f'{MODULE_DIR}/{path.name}'] == path.read_bytes(), path.name)
    return gzip.compress(result, compresslevel=9, mtime=0)


def avb(path):
    info = run('avbtool', 'info_image', '--image', path)
    salt = re.search(r'Salt:\s+([0-9a-f]+)', info)[1]
    props = re.findall(r"Prop: (\S+) -> '([^']*)'", info)
    return salt, props


def pack_image(source, target, modules, kernel):
    part = target.stem
    image = source.read_bytes()
    require(sha(image) == BASES[part], f'unexpected input: {source}')
    header = bytearray(image[:PAGE])
    if part == 'boot':
        oldsize, size = struct.unpack_from('<II', header, 8)
        offset = PAGE + align(oldsize)
        ramdisk = image[offset:offset+size]
        raw_ramdisk = gzip.decompress(ramdisk)
        files, *_ = records(raw_ramdisk)
        # Clean boot: init is the literal init path. KernelSU boot: init is the
        # patched ELF and the real init is linked as init.real.
        require(files.get('init') in (b'/system/bin/init',) or
                (files.get('init', b'')[:4] == b'\x7fELF' and 'init.real' in files),
                'unexpected boot init')
        ksu_path = os.environ.get("KERNELSU_KO")
        if ksu_path:
            raw = replace_record_data(raw_ramdisk, "kernelsu.ko",
                                      Path(ksu_path).read_bytes())
            ramdisk = gzip.compress(raw, compresslevel=9, mtime=0)
        struct.pack_into('<I', header, 8, len(kernel))
        struct.pack_into('<I', header, 12, len(ramdisk))
        blocks = {'kernel': kernel, 'ramdisk': ramdisk}
    else:
        oldsize = struct.unpack_from('<I', header, 24)[0]
        size = struct.unpack_from('<I', header, 2100)[0]
        offset = PAGE + align(oldsize)
        ramdisk = vendor_archive(image[PAGE:PAGE+oldsize], modules)
        struct.pack_into('<I', header, 24, len(ramdisk))
        # pstore/blk needs best_effort mode on a plain block device (the
        # "oops" partition) to store kmsg dumps across reboots.
        cmdline = bytes(header[28:28+2048]).split(b'\0', 1)[0]
        add = b''
        if b'pstore_blk.' not in cmdline:
            add += b' pstore_blk.best_effort=1'
        if b'log_buf_len=' not in cmdline:
            add += b' log_buf_len=4M'
        if b'ramoops_rsv=' not in cmdline:
            add += (b' ramoops_rsv=0xb0000000,0x400000'
                    b' ramoops.mem_address=0xb0000000'
                    b' ramoops.mem_size=0x400000'
                    b' ramoops.record_size=0x200000'
                    b' ramoops.console_size=0x100000'
                    b' ramoops.pmsg_size=0x40000')
        if add:
            cmdline = cmdline + add
            header[28:28+2048] = cmdline + b'\0' + bytes(2048 - len(cmdline) - 1)
        blocks = {'vendor_ramdisk': ramdisk, 'dtb': image[offset:offset+size]}
    with target.open('xb') as stream:
        stream.write(header)
        for block in blocks.values():
            stream.write(block)
            stream.write(bytes(align(len(block)) - len(block)))
    salt, props = avb(source)
    args = ['avbtool', 'add_hash_footer', '--image', target, '--partition_name', part,
            '--partition_size', str(len(image)), '--algorithm', 'NONE', '--hash_algorithm',
            'sha256', '--salt', salt]
    for key, value in props:
        args.extend(['--prop', f'{key}:{value}'])
    run(*args)
    print(run('avbtool', 'verify_image', '--image', target))
    require(target.stat().st_size == len(image) and avb(target) == (salt, props), 'AVB metadata')
    with target.open('rb') as f:
        require(f.read(PAGE) == header, 'header mismatch')
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        run('unpack_bootimg', '--boot_img', target, '--out', tmp)
        for name, block in blocks.items():
            require((Path(tmp) / name).read_bytes() == block, f'{name} readback failed')
    return {k: sha(v) for k, v in blocks.items()}


def verify_signature(path, cert, temp):
    # Linux appends DER CMS, a 12-byte module_signature and a magic string.
    blob = path.read_bytes()
    magic = b'~Module signature appended~\n'
    require(blob.endswith(magic), f'missing signature: {path.name}')
    end = len(blob) - len(magic) - 12
    size = struct.unpack_from('>I', blob, end+8)[0]
    require(0 < size < end and blob[end+2] == 2, 'invalid PKCS#7 trailer')
    (temp / 'signature').write_bytes(blob[end-size:end])
    (temp / 'content').write_bytes(blob[:end-size])
    # Only accept the matching kernel build certificate, not arbitrary embedded certs.
    subprocess.run(['openssl', 'cms', '-verify', '-binary', '-inform', 'DER', '-in',
                    temp / 'signature', '-content', temp / 'content', '-nointern', '-certfile',
                    cert, '-noverify', '-out', os.devnull], check=True, stderr=subprocess.PIPE)


def versions(path, option):
    return {n: int(c, 16) for c, n in (l.split() for l in run('modprobe', option, path).splitlines())}


def load_order(root, deps):
    explicit = root / 'load.order'
    if explicit.exists():
        names = [line.strip() for line in explicit.read_text().splitlines() if line.strip()]
        require(sorted(names) == sorted(deps), 'load.order must list each module once')
        seen = set()
        for name in names:
            require(deps[name] <= seen, f'{name} before dependencies: {deps[name] - seen}')
            seen.add(name)
        return names
    names = []
    pending = set(deps)
    while pending:
        ready = sorted(n for n in pending if not deps[n] & pending)
        require(ready, f'cyclic module dependencies: {sorted(pending)}')
        names.extend(ready)
        pending.difference_update(ready)
    return names


def stage(build, root, dest, release, temp):
    cert = temp / 'signer.crt'
    run('openssl', 'x509', '-inform', 'DER', '-in', build / 'certs/signing_key.x509', '-out', cert)
    providers = {}
    for line in (build / 'Module.symvers').read_text().splitlines():
        crc, symbol, owner, *_ = line.split()
        if owner == 'vmlinux':
            providers[symbol] = (int(crc, 16), None)
    require(providers.get('module_layout', (0,))[0], 'missing kernel CRC table')
    layout = run('pahole', '-F', 'btf', '-C', 'module', build / 'vmlinux')
    size = int(re.search(r'/\* size: (\d+),', layout)[1])
    report, by_name = {}, {}
    dest.mkdir()
    for path in sorted(root.rglob('*.ko')):
        name = path.name
        require(re.fullmatch(r'[\w-]+\.ko', name, re.ASCII) and name not in report,
                f'duplicate or invalid filename: {path}')
        ko = dest / name
        run('llvm-strip', '-d', '-o', ko, path)
        sections = run('llvm-readelf', '-SW', ko)
        mod = re.search(r'\.gnu\.linkonce\.this_module\s+PROGBITS\s+\S+\s+\S+\s+(\w+)', sections)
        require(mod and int(mod[1], 16) == size, f'module layout mismatch: {name}')
        if re.search(r'\s__ksymtab(?:_gpl)?\s', sections):
            for symbol, crc in versions(ko, '--show-exports').items():
                require(symbol not in providers, f'duplicate export {symbol}')
                providers[symbol] = (crc, name)
        run(build / 'scripts/sign-file', 'sha1', build / 'certs/signing_key.pem',
            build / 'certs/signing_key.x509', ko)
        verify_signature(ko, cert, temp)
        info = {k: run('modinfo', '-F', k, ko) for k in ('name','vermagic','alias','depends','signer')}
        identity = info['name'].replace('-', '_')
        require(identity == ko.stem.replace('-', '_') and identity not in by_name,
                f'duplicate or mismatched module name: {name}')
        by_name[identity] = name
        magic = info['vermagic'].split()
        require(info['signer'] and magic[0] == release and 'modversions' in magic
                and 'aarch64' in magic, f'bad vermagic or signer: {name}')
        report[name] = info
    require(report, 'no modules found')
    deps = {}
    for name, info in report.items():
        ko = dest / name
        crcs = versions(ko, '--show-modversions')
        imports = {l.split()[-1] for l in run('llvm-nm', '-u', ko).splitlines() if l.split()[0]=='U'}
        missing = (imports | {'module_layout'}) - crcs.keys()
        # A symbol whose CRC could not be generated on the kernel side
        # (providers[sym] == 0, e.g. drm_crtc_add_crc_entry under Kleaf)
        # has no modversion entry in the consumer either; the loader only
        # warns ("no symbol version for ...", kernel/module/version.c) and
        # still loads the module.
        missing = {symbol for symbol in missing
                   if providers.get(symbol, (0, None))[0] != 0}
        require(not missing, f'{name}: unversioned imports {sorted(missing)}')
        required = set()
        for symbol, crc in crcs.items():
            require(symbol in providers, f'{name}: missing {symbol}')
            expected, provider = providers[symbol]
            require(crc == expected, f'{name}: CRC mismatch for {symbol}')
            if provider:
                required.add(provider)
        declared = {by_name.get(v.replace('-', '_')) for v in info['depends'].split(',') if v}
        require(required == declared, f'{name}: depends={declared} but imports from {required}')
        deps[name] = required
        info['total'] = len(crcs)
        info['sha256'] = sha(ko.read_bytes())
    order = load_order(root, deps)
    aliases, dep_lines = [], []
    for name in order:
        info = report[name]
        aliases.extend(f"alias {a} {info['name']}\n" for a in info['alias'].splitlines())
        need = ''.join(f' /{MODULE_DIR}/{v}' for v in order if v in deps[name])
        dep_lines.append(f'/{MODULE_DIR}/{name}:{need}\n')
    (dest / 'modules.alias').write_text(''.join(aliases))
    (dest / 'modules.dep').write_text(''.join(dep_lines))
    (dest / 'modules.load').write_text(''.join(f'{m}\n' for m in order))
    for kind in ['options', 'softdep']:
        (dest / ('modules.' + kind)).touch()
    return report, order


def main(build, clean_boot, original_vendor_boot, new_dist, module_root):
    require(not os.path.lexists(new_dist), 'destination must be new')
    config = set((build / '.config').read_text().splitlines())
    for key in ['ARM64_4K_PAGES', 'MODULES', 'MODVERSIONS', 'MODULE_SIG', 'MODULE_SIG_SHA1']:
        require(f'CONFIG_{key}=y' in config, f'missing CONFIG_{key}')
    release = (build / 'include/config/kernel.release').read_text().strip()
    require(release.startswith('6.18.'), 'wrong module directory version')
    kernel = (build / 'arch/arm64/boot/Image.gz').read_bytes()
    image = gzip.decompress(kernel)
    require(image[56:60] == b'ARM\x64' and b'Linux version ' + release.encode() + b' ' in image,
            'wrong kernel architecture or release')
    del image
    with tempfile.TemporaryDirectory(dir=new_dist.parent) as tmp:
        dest = Path(tmp) / 'pair'
        dest.mkdir()
        modules, order = stage(build, module_root, dest / 'modules', release, Path(tmp))
        report = dict(release=release, kernel=sha(kernel), modules=modules, load_order=order,
                      modversions=True, module_sig=True, sources=BASES)
        for part, source in [('boot', clean_boot), ('vendor_boot', original_vendor_boot)]:
            report[part] = pack_image(source, dest / (part + '.img'), dest / 'modules', kernel)
        (dest / 'kmi.json').write_text(json.dumps(report, indent=2) + '\n')
        names = sorted(str(p.relative_to(dest)) for p in dest.rglob('*') if p.is_file())
        with (dest / 'SHA256SUMS').open('xb') as fp:
            subprocess.run(['sha256sum', *names], cwd=dest, stdout=fp, check=True)
        subprocess.run(['sha256sum', '-c', 'SHA256SUMS'], cwd=dest, check=True)
        dest.rename(new_dist)
    print(release, len(order), 'modules;', sum(v['total'] for v in modules.values()), 'CRCs')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ['build', 'clean_boot', 'original_vendor_boot', 'new_dist', 'module_root']:
        parser.add_argument(name, type=Path)
    main(**{k: v.absolute() for k, v in vars(parser.parse_args()).items()})
