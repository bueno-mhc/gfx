// Fixture of AssetMigration.FileReadsOutsideTheAllowListAreFound: a cache file, allowed by name (never compiled).
void
store()
{
    HANDLE file = CreateFileW(L"cache.bin", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
}
