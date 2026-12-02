// The conformance harness every importer passes (shared by the import tests). Templates only, no #include: include it after
// <gtest/gtest.h> and the imports of std and gfx.assets.import.
#pragma once

namespace gfx::tests
{

using namespace gfx::assets;

/// The conformance harness every importer passes: each source of @p corpus imports, is probed as its importer's, imports
/// the same twice and on eight threads at once, stops when cancelled, refuses a source one byte over the byte limit, and on
/// 48 truncations and 300 single-byte mutations of each source returns a result or an error of the expected codes (never a
/// crash, never an exception).
template<class Imported, class Settings>
void
check_conformance(const Importer<Imported, Settings>& importer,
                  std::span<const std::pair<std::string, std::vector<std::byte>>> corpus,
                  const Settings& settings,
                  const FileSource* files = nullptr)
{
    const ImporterInformation& information = importer.information();
    SCOPED_TRACE(information.identifier);
    EXPECT_FALSE(information.identifier.empty());
    EXPECT_FALSE(information.license.empty());
    EXPECT_FALSE(information.extensions.empty());
    for (const auto& [path, bytes] : corpus)
    {
        SCOPED_TRACE(path);
        const ByteSource source{.bytes = bytes, .path = path};
        const ImportContext context{.files = files};
        ASSERT_NE(importer.probe(bytes, path), ProbeResult::NOT_THIS_FORMAT);
        const std::expected<Imported, ImportError> first = importer.import(source, settings, context);
        ASSERT_TRUE(first) << first.error().message;
        const std::expected<Imported, ImportError> second = importer.import(source, settings, context);
        ASSERT_TRUE(second);
        EXPECT_TRUE(*first == *second) << "not deterministic";

        // Eight threads at once (thread-safe importers).
        if (has_any(information.capabilities, ImporterCapability::THREAD_SAFE))
        {
            std::array<std::optional<Imported>, 8> results{};
            {
                std::vector<std::jthread> threads;
                for (std::size_t thread = 0; thread < results.size(); ++thread)
                {
                    threads.emplace_back([&, thread]
                                         {
                                             std::expected<Imported, ImportError> imported = importer.import(source, settings, context);
                                             if (imported)
                                             {
                                                 results[thread] = std::move(*imported);
                                             }
                                         });
                }
            }
            for (const std::optional<Imported>& result : results)
            {
                ASSERT_TRUE(result.has_value());
                EXPECT_TRUE(*result == *first);
            }
        }

        // Cancelled; over the byte limit.
        std::stop_source stop;
        stop.request_stop();
        const std::expected<Imported, ImportError> cancelled = importer.import(source, settings, ImportContext{.files = files, .cancel = stop.get_token()});
        ASSERT_FALSE(cancelled);
        EXPECT_EQ(cancelled.error().code, ImportErrorCode::CANCELLED);
        const std::expected<Imported, ImportError> limited =
            importer.import(source, settings, ImportContext{.files = files, .limits = {.maximum_bytes = bytes.size() - 1}});
        ASSERT_FALSE(limited);
        EXPECT_EQ(limited.error().code, ImportErrorCode::LIMIT_EXCEEDED);

        // Truncated and mutated: a result or an error of the expected codes.
        const auto acceptable = [](const std::expected<Imported, ImportError>& result)
        {
            if (result)
            {
                return true;
            }
            const ImportErrorCode code = result.error().code;
            return code == ImportErrorCode::TRUNCATED || code == ImportErrorCode::CORRUPT || code == ImportErrorCode::NOT_THIS_FORMAT
                   || code == ImportErrorCode::INVALID_CONTENT || code == ImportErrorCode::UNSUPPORTED || code == ImportErrorCode::LIMIT_EXCEEDED
                   || code == ImportErrorCode::INPUT_OUTPUT;
        };
        for (std::size_t step = 0; step < 48; ++step)
        {
            const std::size_t length = bytes.size() * step / 48;
            const ByteSource truncated{.bytes = std::span{bytes}.first(length), .path = path};
            const std::expected<Imported, ImportError> result = importer.import(truncated, settings, context);
            ASSERT_TRUE(acceptable(result)) << "truncated to " << length << ": " << to_string(result.error().code) << " " << result.error().message;
        }
        std::mt19937 random{42};
        std::vector<std::byte> mutated = bytes;
        for (std::size_t mutation = 0; mutation < 300 && !bytes.empty(); ++mutation)
        {
            mutated = bytes;
            const std::size_t at = random() % mutated.size();
            mutated[at] = static_cast<std::byte>(random() & 0xFFU);
            if (mutation % 3 == 0)
            {
                mutated[random() % mutated.size()] = static_cast<std::byte>(random() & 0xFFU);
            }
            const std::expected<Imported, ImportError> result = importer.import(ByteSource{.bytes = mutated, .path = path}, settings, context);
            ASSERT_TRUE(acceptable(result)) << "mutation " << mutation << ": " << to_string(result.error().code) << " " << result.error().message;
        }
    }
}

} // namespace gfx::tests
