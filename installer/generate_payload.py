"""Build a deduplicated, offline Windows resource payload from the two modules."""
import argparse
import ctypes
from ctypes import wintypes
import hashlib
from pathlib import Path

p=argparse.ArgumentParser(description=__doc__)
p.add_argument("camera",type=Path)
p.add_argument("filter",type=Path)
p.add_argument("output",type=Path)
args=p.parse_args()
out=args.output.resolve()
out.mkdir(parents=True,exist_ok=True)
lib=ctypes.WinDLL("cabinet.dll",use_last_error=True)
size=ctypes.c_size_t
lp=ctypes.c_void_p
lib.CreateCompressor.argtypes=[wintypes.DWORD,lp,ctypes.POINTER(lp)]
lib.CreateCompressor.restype=wintypes.BOOL
lib.Compress.argtypes=[lp,lp,size,lp,size,ctypes.POINTER(size)]
lib.Compress.restype=wintypes.BOOL
lib.CloseCompressor.argtypes=[lp]
lib.CloseCompressor.restype=wintypes.BOOL
compressor=lp()
if not lib.CreateCompressor(4,None,ctypes.byref(compressor)):  # XPRESS_HUFF; buffer mode
    raise ctypes.WinError(ctypes.get_last_error())
known={}
rc=["#pragma code_page(65001)",'1 RT_MANIFEST "keyweave.manifest"',"#include <winver.h>",
    "1 VERSIONINFO", "FILEVERSION 1,1,0,0", "PRODUCTVERSION 1,1,0,0", "FILEOS VOS_NT_WINDOWS32",
    "FILETYPE VFT_APP","BEGIN",' BLOCK "StringFileInfo"',' BEGIN','  BLOCK "040904B0"','  BEGIN',
    '   VALUE "FileDescription", "KeyWeave Setup"','   VALUE "ProductName", "KeyWeave"',
    '   VALUE "FileVersion", "1.1.0"','   VALUE "ProductVersion", "1.1.0"','  END',' END',
    ' BLOCK "VarFileInfo"',' BEGIN','  VALUE "Translation", 0x409, 1200',' END','END']
# Numeric resource type avoids depending on the manifest macro header.
rc[1]='1 24 "keyweave.manifest"'
inc=[]
names=("bridge.hlsl","classic-core.effect","classic-edge.effect","denoise-lut-2-2-6.i32",
       "denoise.hlsl","pack16_yuv.effect","reverse16_yuv.effect")
try:
    for flag,build,mod in ((1,args.camera,"cyanmirror-classic-camera"),(2,args.filter,"cyanmirror-classic-filter")):
        entries=[(build/(mod+".dll"),f"obs-plugins/64bit/{mod}.dll")]
        entries += [(build/"data"/x,f"data/obs-plugins/{mod}/{x}") for x in names]
        for path,target in entries:
            raw=path.read_bytes()
            assert 0<len(raw)<=4*1024*1024,path
            if path.suffix.lower()==".dll":
                assert raw[:2]==b"MZ",path
            digest=hashlib.sha256(raw).hexdigest()
            if digest not in known:
                ri=1000+len(known)
                src=ctypes.create_string_buffer(raw)
                n=size()
                lib.Compress(compressor,src,len(raw),None,0,ctypes.byref(n))
                if not n.value:
                    raise ctypes.WinError(ctypes.get_last_error())
                dst=ctypes.create_string_buffer(n.value)
                if not lib.Compress(compressor,src,len(raw),dst,n.value,ctypes.byref(n)):
                    raise ctypes.WinError(ctypes.get_last_error())
                compressed=n.value<len(raw)
                binary=dst.raw[:n.value] if compressed else raw
                fname=f"payload-{ri}.bin"
                (out/fname).write_bytes(binary)
                rc.append(f'{ri} RCDATA "{fname}"')
                known[digest]=(ri,compressed)
            ri,compressed=known[digest]
            inc.append(f'{{L"{target}", {ri}, {len(raw)}, {flag}, {str(compressed).lower()}}},')
finally:
    lib.CloseCompressor(compressor)
(out/"payload.rc").write_text("\n".join(rc)+"\n",encoding="ascii")
(out/"payload.inc").write_text("\n".join(inc)+"\n",encoding="ascii")
print(f"Embedded {len(inc)} files as {len(known)} unique resources.")
