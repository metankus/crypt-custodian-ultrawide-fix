; version.dll proxy stubs (x64): every export jumps to the real system version.dll.
EXTERN g_procs:QWORD

STUB MACRO idx, name
name PROC
    jmp qword ptr [g_procs + idx * 8]
name ENDP
ENDM

.code
STUB 0, Proxy_GetFileVersionInfoA
STUB 1, Proxy_GetFileVersionInfoByHandle
STUB 2, Proxy_GetFileVersionInfoExA
STUB 3, Proxy_GetFileVersionInfoExW
STUB 4, Proxy_GetFileVersionInfoSizeA
STUB 5, Proxy_GetFileVersionInfoSizeExA
STUB 6, Proxy_GetFileVersionInfoSizeExW
STUB 7, Proxy_GetFileVersionInfoSizeW
STUB 8, Proxy_GetFileVersionInfoW
STUB 9, Proxy_VerFindFileA
STUB 10, Proxy_VerFindFileW
STUB 11, Proxy_VerInstallFileA
STUB 12, Proxy_VerInstallFileW
STUB 13, Proxy_VerLanguageNameA
STUB 14, Proxy_VerLanguageNameW
STUB 15, Proxy_VerQueryValueA
STUB 16, Proxy_VerQueryValueW
END
