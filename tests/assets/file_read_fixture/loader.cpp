// Fixture of AssetMigration.FileReadsOutsideTheAllowListAreFound: a library loading its content itself (never compiled).
// std::ifstream in a comment is not a read.
auto
load_level(const char* path) -> int
{
    std::ifstream stream{path, std::ios::binary};
    FILE* handle = fopen(path, "rb");
    unsigned char* pixels = stbi_load(path, &width, &height, &channels, 4);
    unsigned char* decoded = stbi_load_from_memory(bytes, size, &width, &height, &channels, 4);
    return 0;
}
