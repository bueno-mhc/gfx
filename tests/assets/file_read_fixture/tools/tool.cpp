// Fixture of AssetMigration.FileReadsOutsideTheAllowListAreFound: a build-time tool, allowed by directory (never compiled).
auto
main() -> int
{
    std::ofstream output{"out.bin", std::ios::binary};
    return 0;
}
