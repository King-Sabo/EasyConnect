/*
 * versioninfo.rc.inc - shared VERSIONINFO body for the EasyConnect binaries.
 *
 * Each tool's .rc includes <windows.h> and version.h, defines EC_FILENAME and
 * EC_DESC for itself, then includes this file. Keeping the block here means
 * the three exes carry identical, consistent version metadata.
 */
#ifdef _DEBUG
#  define EC_FILEFLAGS VS_FF_DEBUG
#else
#  define EC_FILEFLAGS 0
#endif

VS_VERSION_INFO VERSIONINFO
    FILEVERSION    EC_VER_RC
    PRODUCTVERSION EC_VER_RC
    FILEFLAGSMASK  VS_FFI_FILEFLAGSMASK
    FILEFLAGS      EC_FILEFLAGS
    FILEOS         VOS_NT_WINDOWS32
    FILETYPE       VFT_APP
    FILESUBTYPE    VFT2_UNKNOWN
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        /* 040904B0 = US English, Unicode */
        BLOCK "040904B0"
        BEGIN
            VALUE "CompanyName",      EC_COMPANY
            VALUE "FileDescription",  EC_DESC
            VALUE "FileVersion",      EC_VER_STRING
            VALUE "InternalName",     EC_FILENAME
            VALUE "OriginalFilename", EC_FILENAME
            VALUE "ProductName",      EC_PRODUCT
            VALUE "ProductVersion",   EC_VER_STRING
            VALUE "LegalCopyright",   EC_COPYRIGHT
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x409, 1200
    END
END
