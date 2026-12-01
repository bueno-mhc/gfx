// Toolchain defect detector (tests/toolchain/defects/CMakeLists.txt): GCC 16 at -O2 miscompiles a loop nest that a goto
// from another branch enters, as stb_image's HDR loader does (its run-length branch falls back to the flat loop). The
// flat branch runs here (width < 8, the goto is never taken), yet the rows past the first are written at twice their
// offset. The program exits 0 while the defect exists (the data read back wrong), 1 once the compiler is fixed;
// -fno-thread-jumps avoids it.
#include <cstdio>
#include <cstdlib>

struct Reader
{
    const unsigned char* position;
    const unsigned char* end;
};

[[gnu::noinline]] static int next_byte(Reader* reader)
{
    if (reader->position < reader->end)
    {
        return *reader->position++;
    }
    return 0;
}

[[gnu::noinline]] static void read_bytes(Reader* reader, unsigned char* out, int count)
{
    for (int index = 0; index < count; ++index)
    {
        out[index] = static_cast<unsigned char>(next_byte(reader));
    }
}

static void convert(float* output, const unsigned char* input)
{
    output[0] = static_cast<float>(input[0]);
    output[1] = static_cast<float>(input[1]);
}

[[gnu::noinline]] float* load(Reader* reader, int width, int height)
{
    float* data = static_cast<float*>(std::malloc(sizeof(float) * 2 * static_cast<std::size_t>(width * height)));
    int i = 0;
    int j = 0;
    if (width < 8)
    {
        for (j = 0; j < height; ++j)
        {
            for (i = 0; i < width; ++i)
            {
                unsigned char pair[2];
            main_loop:
                read_bytes(reader, pair, 2);
                convert(data + j * width * 2 + i * 2, pair);
            }
        }
    }
    else
    {
        for (j = 0; j < height; ++j)
        {
            const int first = next_byte(reader);
            if (first != 2)
            {
                unsigned char pair[2];
                pair[0] = static_cast<unsigned char>(first);
                pair[1] = static_cast<unsigned char>(next_byte(reader));
                convert(data, pair);
                i = 1;
                j = 0;
                goto main_loop;
            }
            for (i = 0; i < width; ++i)
            {
                unsigned char pair[2];
                read_bytes(reader, pair, 2);
                convert(data + (j * width + i) * 2, pair);
            }
        }
    }
    return data;
}

int main()
{
    unsigned char bytes[32];
    for (int index = 0; index < 32; ++index)
    {
        bytes[index] = static_cast<unsigned char>(index + 10);
    }
    Reader reader{bytes, bytes + 32};
    float* data = load(&reader, 4, 4);
    int wrong = 0;
    for (int index = 0; index < 32; ++index)
    {
        if (data[index] != static_cast<float>(index + 10))
        {
            ++wrong;
        }
    }
    std::printf("%d of 32 values read back wrong%s\n", wrong, wrong != 0 ? ": the defect exists" : ": the compiler is fixed");
    std::free(data);
    return wrong != 0 ? 0 : 1;
}
