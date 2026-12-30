import io
import os
import re
import sys
import zipfile
import zlib
from struct import unpack
from urllib.error import HTTPError
from urllib.request import Request, urlopen

SNAPSHOT_HEADER = re.compile(rb'\xf5\xf5\xdc\xdc(?P<length>.{8})(?P<kind>.{8})(?P<hash>[a-f\d]{32})(?P<flags>[^\0]+)\0', re.DOTALL)
ELF_MACHINE_ARM64 = 183

# TODO: support both ELF and Mach-O file
def extract_snapshot_hash_flags(libapp_file):
    with open(libapp_file, 'rb') as f:
        header = SNAPSHOT_HEADER.search(f.read())
    assert header is not None, "Cannot find a Dart snapshot"
    return header['hash'].decode(), header['flags'].decode().strip().split(' ')

def extract_libflutter_info(libflutter_file):
    with open(libflutter_file, 'rb') as f:
        data = f.read()
        machine = int.from_bytes(data[18:20], 'little')
        assert machine == ELF_MACHINE_ARM64, f"Unsupported architecture: {machine}"

        sha_hashes = re.findall(b'\x00([a-f\\d]{40})(?=\x00)', data)
        #print(sha_hashes)
        # all possible engine ids
        engine_ids = [ h.decode() for h in sha_hashes ]
        assert len(engine_ids) == 2, f'found hashes {", ".join(engine_ids)}'
        
        # beta/dev version of flutter might not use stable dart version (we can get dart version from sdk with found engine_id)
        # support stable, beta and dev channels
        m = re.search(br'\x00([\d\w\.-]+) \((stable|beta|dev)\)', data)
        if m is None:
            dart_version = None
        else:
            dart_version = m.group(1).decode()
        
    return engine_ids, dart_version, 'arm64', 'android'

def get_dart_sdk_url_size(engine_ids):
    #url = f'https://storage.googleapis.com/dart-archive/channels/stable/release/3.0.3/sdk/dartsdk-windows-x64-release.zip'
    for engine_id in engine_ids:
        url = f'https://storage.googleapis.com/flutter_infra_release/flutter/{engine_id}/dart-sdk-windows-x64.zip'
        try:
            with urlopen(Request(url, method='HEAD')) as resp:
                return engine_id, url, int(resp.headers['Content-Length'])
        except HTTPError as error:
            if error.code != 404:
                raise
    
    return None, None, None

def get_dart_commit(url):
    # in downloaded zip
    # * dart-sdk/revision - the dart commit id of https://github.com/dart-lang/sdk/
    # * dart-sdk/version  - the dart version
    # revision and version zip file records should be in first 4096 bytes
    # reading no more than that in case a server does not support range
    commit_id = None
    dart_version = None
    with urlopen(Request(url, headers={"Range": "bytes=0-4096"})) as r:
        fp = io.BytesIO(r.read(4096))
    
    while fp.tell() < 4096-30 and (commit_id is None or dart_version is None):
        #sig, ver, flags, compression, filetime, filedate, crc, compressSize, uncompressSize, filenameLen, extraLen = unpack(fp, '<IHHHHHIIIHH')
        _, _, _, compMethod, _, _, _, compressSize, _, filenameLen, extraLen = unpack('<IHHHHHIIIHH', fp.read(30))
        filename = fp.read(filenameLen)
        #print(filename)
        if extraLen > 0:
            fp.seek(extraLen, io.SEEK_CUR)
        data = fp.read(compressSize)
        
        # expect compression method to be zipfile.ZIP_DEFLATED
        assert compMethod == zipfile.ZIP_DEFLATED, 'Unexpected compression method'
        if filename == b'dart-sdk/revision':
            commit_id = zlib.decompress(data, wbits=-zlib.MAX_WBITS).decode().strip()
        elif filename == b'dart-sdk/version':
            dart_version = zlib.decompress(data, wbits=-zlib.MAX_WBITS).decode().strip()
    
    # TODO: if no revision and version in first 4096 bytes, get the file location from the first zip dir entries at the end of file (less than 256KB)
    return commit_id, dart_version

def extract_dart_info(libapp_file: str, libflutter_file: str):
    snapshot_hash, flags = extract_snapshot_hash_flags(libapp_file)
    #print('snapshot hash', snapshot_hash)
    #print(flags)

    engine_ids, dart_version, arch, os_name = extract_libflutter_info(libflutter_file)
    # print('possible engine ids', engine_ids)
    # print('dart version', dart_version)

    if dart_version is None:
        engine_id, sdk_url, sdk_size = get_dart_sdk_url_size(engine_ids)
        # print(engine_id)
        # print(sdk_url)
        # print(sdk_size)

        commit_id, dart_version = get_dart_commit(sdk_url)
        # print(commit_id)
        # print(dart_version)
        #assert dart_version == dart_version_sdk
    
    # TODO: os (android or ios) and architecture (arm64 or x64)
    return dart_version, snapshot_hash, flags, arch, os_name


if __name__ == "__main__":
    libdir = sys.argv[1]
    libapp_file = os.path.join(libdir, 'libapp.so')
    libflutter_file = os.path.join(libdir, 'libflutter.so')

    print(extract_dart_info(libapp_file, libflutter_file))
