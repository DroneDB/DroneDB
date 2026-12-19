/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The metadata-util program itself (vendor/metadata-util/PROTOCOL.md), driven through process::Session the
// way a host drives it and without the client of libddb: the version line, a bad or unknown or
// oversized request that must not stop the server, what stdout carries, the answer to a missing
// file or a file that is not an image, the limits on a tag, pipelined requests, end of input, and
// the dump command against the answers of --serve. The program is the one built next to the test
// binary. Waits are bounded deadlines, never sleeps used for synchronization.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include <zlib.h>

#include "exif_helper_pool.h"
#include "fs.h"
#include "gtest/gtest.h"
#include "image_with_packet.h"
#include "json.h"
#include "mio.h"
#include "odm_project_support.h"
#include "process_runner.h"
#include "testarea.h"
#include "tool_locator.h"

namespace
{
    using namespace ddb;
    using process::Session;
    using std::chrono::milliseconds;
    using std::chrono::seconds;

    // How long a step that must succeed may take before the test calls it hung
    constexpr seconds kPatience(30);
    constexpr size_t kMaxLine = 64 * 1024 * 1024;
    constexpr size_t kRequestLimit = 16 * 1024 * 1024;
    constexpr size_t kTagLimit = 65536;

    Session::Clock::time_point patiently() { return Session::Clock::now() + kPatience; }

    // A TIFF of 4 x 4 pixels: a header and an IFD of the two size tags (little endian, 38 bytes)
    std::string tinyTiff()
    {
        const unsigned char bytes[] = {'I', 'I', 42, 0, 8, 0, 0, 0,  // header, IFD at 8
                                       2, 0,                         // two entries
                                       0, 1, 3, 0, 1, 0, 0, 0, 4, 0, 0, 0, // ImageWidth, Short, 1, 4
                                       1, 1, 3, 0, 1, 0, 0, 0, 4, 0, 0, 0, // ImageLength, Short, 1, 4
                                       0, 0, 0, 0};                  // no next IFD
        return std::string(reinterpret_cast<const char *>(bytes), sizeof(bytes));
    }

    fs::path exifTool()
    {
        return tools::findTool(exif::kMetadataUtilName, exif::kMetadataUtilEnv);
    }

    void writeFile(const fs::path &file, const std::string &content)
    {
        std::ofstream out(file, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    // The program, run to its end with the arguments given and nothing on stdin
    struct ToolRun
    {
        std::vector<std::string> lines;
        std::string stderrText;
        bool exited = false;
        int exitCode = -1;
    };

    ToolRun runTool(const std::vector<std::string> &args)
    {
        ToolRun run;
        Session session;
        if (!session.start(exifTool(), args))
        {
            ADD_FAILURE() << session.startError();
            return run;
        }
        session.closeStdin();
        for (;;)
        {
            const auto line = session.readLine(patiently(), kMaxLine);
            if (line.status != Session::ReadStatus::Line)
            {
                EXPECT_EQ(line.status, Session::ReadStatus::Eof);
                if (!line.line.empty())
                    run.lines.push_back(line.line);
                break;
            }
            run.lines.push_back(line.line);
        }
        EXPECT_TRUE(session.wait(patiently()));
        run.exited = session.exitStatus().exited;
        run.exitCode = session.exitStatus().exitCode;
        run.stderrText = session.stderrTail();
        return run;
    }

    // A running --serve
    class Server
    {
      public:
        Server()
        {
            started_ = session_.start(exifTool(), {"--serve"});
            EXPECT_TRUE(started_) << session_.startError();
        }

        bool started() const { return started_; }

        void send(const std::string &line)
        {
            ASSERT_EQ(session_.writeLine(line, patiently()), Session::WriteStatus::Ok);
        }

        // The next response line; the test fails when there is none
        std::string receive()
        {
            const auto reply = session_.readLine(patiently(), kMaxLine);
            EXPECT_EQ(reply.status, Session::ReadStatus::Line);
            return reply.line;
        }

        std::string ask(const std::string &line)
        {
            send(line);
            return receive();
        }

        nlohmann::json askJson(const std::string &line)
        {
            const std::string reply = ask(line);
            const auto parsed = nlohmann::json::parse(reply, nullptr, false);
            EXPECT_TRUE(parsed.is_object()) << "not a JSON object: " << reply.substr(0, 200);
            return parsed;
        }

        Session &session() { return session_; }

      private:
        Session session_;
        bool started_ = false;
    };

    std::string readRequest(int64_t id, const fs::path &path)
    {
        return nlohmann::json{{"id", id}, {"op", "read"}, {"path", io::toUtf8(path)}}.dump();
    }

    std::string writeRequest(int64_t id, const fs::path &path, const std::string &key, const std::string &value)
    {
        return nlohmann::json{{"id", id},
                              {"op", "write"},
                              {"path", io::toUtf8(path)},
                              {"set", nlohmann::json::array({{{"key", key}, {"value", value}}})}}
            .dump();
    }

    // A folder with a TIFF (size tags only), a text file and a folder, and the program located
    class MetadataUtilToolTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            ASSERT_FALSE(exifTool().empty()) << "metadata-util is built next to the test binary";
            area_ = std::make_unique<TestArea>(std::string("ExifTool.") +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                               true);
            tiff_ = area_->getFolder() / "image.tif";
            writeFile(tiff_, tinyTiff());
            text_ = area_->getFolder() / "text.jpg";
            writeFile(text_, "this is not an image");
            missing_ = area_->getFolder() / "missing.jpg";
        }

        std::unique_ptr<TestArea> area_;
        fs::path tiff_;
        fs::path text_;
        fs::path missing_;
    };

    // ------------------------------------------------------------------ --version

    TEST(MetadataUtilTool, versionPrintsOneLineAndExitsZero)
    {
        ASSERT_FALSE(exifTool().empty()) << "metadata-util is built next to the test binary";
        const ToolRun run = runTool({"--version"});
        ASSERT_EQ(run.lines.size(), 1u);
        EXPECT_TRUE(std::regex_match(run.lines[0],
                                     std::regex(R"(metadata-util \S+ \(Exiv2 [0-9]+\.[0-9]+\.[0-9]+\) protocol 1\.1)")))
            << run.lines[0];
        EXPECT_TRUE(run.exited);
        EXPECT_EQ(run.exitCode, 0);
        EXPECT_TRUE(run.stderrText.empty()) << run.stderrText;
    }

    // ------------------------------------------------------------------ --serve

    TEST_F(MetadataUtilToolTest, aLineThatIsNotAValidRequestIsARequestErrorAndTheNextOneIsServed)
    {
        Server server;
        ASSERT_TRUE(server.started());
        struct Case
        {
            const char *line;
            const char *id; // the id of the answer, as JSON
        };
        for (const Case &c : {Case{"this is not json", "null"}, // no id can be told
                              Case{R"([1,2,3])", "null"},
                              Case{R"({"op":"read","path":"x"})", "null"},            // no id
                              Case{R"({"id":"one","op":"read","path":"x"})", "null"}, // id is not an integer
                              Case{R"({"id":1,"op":"read"})", "1"},                   // no path
                              Case{R"({"id":1,"op":"write","path":"x","set":5})", "1"},
                              Case{R"({"id":41,"op":"frobnicate","path":"x"})", "41"}}) // an unknown operation
        {
            SCOPED_TRACE(c.line);
            const auto reply = server.askJson(c.line);
            EXPECT_FALSE(reply.value("ok", true));
            EXPECT_EQ(reply.value("error", ""), "request");
            EXPECT_EQ(reply.value("id", nlohmann::json("missing")).dump(), c.id);
            EXPECT_FALSE(reply.value("message", "").empty());
        }

        const auto good = server.askJson(readRequest(3, tiff_));
        EXPECT_TRUE(good.value("ok", false)) << "still served";
        EXPECT_EQ(good.value("id", int64_t(-1)), 3);
    }

    TEST_F(MetadataUtilToolTest, aFileThatCannotBeReadIsAnErrorOfTheFileAndTheNextOneIsServed)
    {
        Server server;
        ASSERT_TRUE(server.started());
        struct Case
        {
            const char *name;
            fs::path path;
            const char *error;
        };
        for (const Case &c : {Case{"not there", missing_, "open"}, Case{"a folder", area_->getFolder(), "open"},
                              Case{"not an image", text_, "exiv2"}})
        {
            SCOPED_TRACE(c.name);
            const auto reply = server.askJson(readRequest(5, c.path));
            EXPECT_FALSE(reply.value("ok", true));
            EXPECT_EQ(reply.value("error", ""), c.error);
            EXPECT_EQ(reply.value("id", int64_t(-1)), 5);
            EXPECT_FALSE(reply.value("message", "").empty());
        }
        EXPECT_TRUE(server.askJson(readRequest(7, tiff_)).value("ok", false)) << "still served";
    }

    TEST_F(MetadataUtilToolTest, standardOutputCarriesNothingButResponseLines)
    {
        Server server;
        ASSERT_TRUE(server.started());
        // Failures of every kind, all on the same server: one object per request and no more lines
        const std::vector<std::string> requests = {readRequest(1, tiff_),
                                                   readRequest(2, text_),
                                                   readRequest(3, missing_),
                                                   "garbage",
                                                   R"({"id":4,"op":"nope"})",
                                                   writeRequest(5, tiff_, "Exif.Image.Make", "Acme"),
                                                   writeRequest(6, tiff_, "Not.A.Key", "x"),
                                                   readRequest(7, tiff_)};
        for (const auto &request : requests)
            server.send(request);
        for (size_t i = 0; i < requests.size(); i++)
        {
            const std::string line = server.receive();
            const auto parsed = nlohmann::json::parse(line, nullptr, false);
            EXPECT_TRUE(parsed.is_object() && parsed.contains("ok")) << "response " << i << ": " << line.substr(0, 200);
        }
        // Nothing more is pending: a deadline in the past finds no line
        EXPECT_EQ(server.session().readLine(Session::Clock::now() - seconds(1), kMaxLine).status,
                  Session::ReadStatus::Timeout);
    }

    TEST_F(MetadataUtilToolTest, pipelinedRequestsAreAnsweredInOrder)
    {
        Server server;
        ASSERT_TRUE(server.started());
        constexpr int count = 20;
        std::string batch;
        for (int i = 0; i < count; i++)
        {
            // Every third request fails, so the order does not depend on the kind of answer
            const fs::path &path = i % 3 == 2 ? missing_ : tiff_;
            batch += readRequest(1000 + i, path) + "\n";
        }
        ASSERT_EQ(server.session().write(batch, patiently()), Session::WriteStatus::Ok);
        for (int i = 0; i < count; i++)
        {
            const auto reply = nlohmann::json::parse(server.receive(), nullptr, false);
            ASSERT_TRUE(reply.is_object());
            EXPECT_EQ(reply.value("id", int64_t(-1)), 1000 + i);
            EXPECT_EQ(reply.value("ok", false), i % 3 != 2) << i;
        }
    }

    TEST_F(MetadataUtilToolTest, aRequestLineOverSixteenMebibytesIsRejectedAndTheNextOneIsServed)
    {
        Server server;
        ASSERT_TRUE(server.started());
        // Valid JSON in every way but its length
        std::string big = R"({"id":77,"op":"read","path":")";
        big.append(kRequestLimit + 1024, 'a');
        big += "\"}";
        ASSERT_GT(big.size(), kRequestLimit);
        const auto reply = server.askJson(big);
        EXPECT_FALSE(reply.value("ok", true));
        EXPECT_EQ(reply.value("error", ""), "request");

        // The next line is not taken for the tail of the long one
        const auto next = server.askJson(readRequest(78, tiff_));
        EXPECT_TRUE(next.value("ok", false));
        EXPECT_EQ(next.value("id", int64_t(-1)), 78);
    }

    TEST_F(MetadataUtilToolTest, endOfInputEndsTheServerWithinOneSecond)
    {
        Server server;
        ASSERT_TRUE(server.started());
        EXPECT_TRUE(server.askJson(readRequest(1, tiff_)).value("ok", false));
        server.session().closeStdin();
        EXPECT_TRUE(server.session().wait(Session::Clock::now() + seconds(1)));
        EXPECT_TRUE(server.session().exitStatus().exited);
        EXPECT_EQ(server.session().exitStatus().exitCode, 0);
        const auto rest = server.session().readLine(patiently(), kMaxLine);
        EXPECT_EQ(rest.status, Session::ReadStatus::Eof);
        EXPECT_TRUE(rest.line.empty()) << "no output after the last response";
    }

    TEST_F(MetadataUtilToolTest, endOfInputBeforeAnyRequestEndsTheServerToo)
    {
        Server server;
        ASSERT_TRUE(server.started());
        server.session().closeStdin();
        EXPECT_TRUE(server.session().wait(Session::Clock::now() + seconds(1)));
        EXPECT_EQ(server.session().exitStatus().exitCode, 0);
    }

    // ------------------------------------------------------------------ tags

    TEST_F(MetadataUtilToolTest, aTagHasAtLeastThreeComponentValuesWithNullsWhereThereIsNoComponent)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const auto written = server.askJson(writeRequest(1, tiff_, "Exif.Image.Make", "A"));
        ASSERT_TRUE(written.value("ok", false)) << written.dump().substr(0, 300);

        const auto reply = server.askJson(readRequest(2, tiff_));
        ASSERT_TRUE(reply.value("ok", false));
        EXPECT_EQ(reply.value("width", 0), 4);
        EXPECT_EQ(reply.value("height", 0), 4);
        ASSERT_TRUE(reply["exif"].is_array());
        ASSERT_TRUE(reply["xmp"].is_array());

        bool sawWidth = false;
        bool sawMake = false;
        for (const auto &tag : reply["exif"])
        {
            ASSERT_TRUE(tag.contains("k") && tag.contains("t") && tag.contains("n")) << tag.dump();
            ASSERT_TRUE(tag.contains("v")) << tag.dump();
            const auto &v = tag["v"];
            const size_t n = tag["n"].get<size_t>();
            EXPECT_GE(v.size(), 3u) << tag["k"];
            EXPECT_LE(v.size(), 64u) << tag["k"];
            EXPECT_EQ(v.size(), std::max<size_t>(std::min<size_t>(n, 64), 3)) << tag["k"];
            for (size_t i = 0; i < v.size(); i++)
            {
                if (i < n)
                {
                    ASSERT_TRUE(v[i].is_array() && v[i].size() == 4) << tag["k"] << "[" << i << "]";
                    EXPECT_TRUE(v[i][0].is_number_integer());
                    EXPECT_TRUE(v[i][1].is_number() || v[i][1].is_string());
                    ASSERT_TRUE(v[i][2].is_array() && v[i][2].size() == 2);
                    EXPECT_TRUE(v[i][3].is_boolean());
                }
                else
                    EXPECT_TRUE(v[i].is_null()) << tag["k"] << "[" << i << "]";
            }
            if (tag["k"] == "Exif.Image.ImageWidth")
            {
                sawWidth = true;
                EXPECT_EQ(tag["n"], 1);
                EXPECT_EQ(tag["s"], "4");
                EXPECT_EQ(v[0][0], 4);
                EXPECT_TRUE(v[1].is_null());
                EXPECT_TRUE(v[2].is_null());
            }
            if (tag["k"] == "Exif.Image.Make")
            {
                sawMake = true;
                EXPECT_EQ(tag["t"], "Ascii");
                EXPECT_EQ(tag["n"], 2) << "the terminator counts";
                EXPECT_EQ(tag["s"], "A");
                EXPECT_EQ(v[0][0], 65);
                EXPECT_TRUE(v[2].is_null());
            }
        }
        EXPECT_TRUE(sawWidth);
        EXPECT_TRUE(sawMake);
    }

    TEST_F(MetadataUtilToolTest, aTagValueOverSixtyFiveThousandBytesIsTruncatedWithoutTextOrValues)
    {
        Server server;
        ASSERT_TRUE(server.started());

        // Exactly the limit is kept; one byte more is cut
        const auto atLimit = server.askJson(writeRequest(1, tiff_, "Exif.Image.ImageDescription", std::string(kTagLimit, 'x')));
        ASSERT_TRUE(atLimit.value("ok", false)) << atLimit.dump().substr(0, 300);
        auto reply = server.askJson(readRequest(2, tiff_));
        ASSERT_TRUE(reply.value("ok", false));
        const nlohmann::json *description = nullptr;
        for (const auto &tag : reply["exif"])
            if (tag["k"] == "Exif.Image.ImageDescription")
                description = &tag;
        ASSERT_NE(description, nullptr);
        EXPECT_FALSE(description->contains("trunc"));
        ASSERT_TRUE(description->contains("s"));
        EXPECT_EQ((*description)["s"].get<std::string>().size(), kTagLimit);
        EXPECT_TRUE(description->contains("v"));

        const auto over = server.askJson(writeRequest(3, tiff_, "Exif.Image.ImageDescription", std::string(kTagLimit + 1, 'x')));
        ASSERT_TRUE(over.value("ok", false)) << over.dump().substr(0, 300);
        ASSERT_EQ(over["tags"].size(), 1u);
        EXPECT_TRUE(over["tags"][0].value("trunc", false)) << "a write answer follows the same rule";
        EXPECT_FALSE(over["tags"][0].contains("s"));

        reply = server.askJson(readRequest(4, tiff_));
        ASSERT_TRUE(reply.value("ok", false));
        description = nullptr;
        for (const auto &tag : reply["exif"])
            if (tag["k"] == "Exif.Image.ImageDescription")
                description = &tag;
        ASSERT_NE(description, nullptr);
        EXPECT_TRUE(description->value("trunc", false));
        EXPECT_FALSE(description->contains("s"));
        EXPECT_FALSE(description->contains("s64"));
        EXPECT_FALSE(description->contains("v"));
        EXPECT_EQ((*description)["t"], "Ascii");
        EXPECT_GT((*description)["n"].get<size_t>(), kTagLimit);
    }

    TEST_F(MetadataUtilToolTest, aWriteIsKeptByTheFileAndAFailedWriteIsAnError)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const auto ok = server.askJson(writeRequest(1, tiff_, "Exif.Image.Model", "Model X"));
        ASSERT_TRUE(ok.value("ok", false));
        ASSERT_EQ(ok["tags"].size(), 1u);
        EXPECT_EQ(ok["tags"][0]["k"], "Exif.Image.Model");
        EXPECT_EQ(ok["tags"][0]["s"], "Model X");
        EXPECT_FALSE(ok["tags"][0].contains("v"));

        const auto bad = server.askJson(writeRequest(2, tiff_, "Not.A.Key", "x"));
        EXPECT_FALSE(bad.value("ok", true));
        EXPECT_EQ(bad.value("error", ""), "exiv2");

        const auto gone = server.askJson(writeRequest(3, missing_, "Exif.Image.Model", "x"));
        EXPECT_FALSE(gone.value("ok", true));
        EXPECT_FALSE(fs::exists(missing_)) << "a write creates no file";

        // A read in another run of the program sees the value
        const ToolRun dump = runTool({"dump", io::toUtf8(tiff_)});
        ASSERT_EQ(dump.lines.size(), 1u);
        EXPECT_NE(dump.lines[0].find("Model X"), std::string::npos) << dump.lines[0].substr(0, 300);
    }

    // ------------------------------------------------------------------ dump

    TEST_F(MetadataUtilToolTest, dumpPrintsTheServeAnswersInArgumentOrderAndExitsZero)
    {
        const fs::path second = area_->getFolder() / "second.tif";
        writeFile(second, tinyTiff());
        {
            Server setup;
            ASSERT_TRUE(setup.started());
            ASSERT_TRUE(setup.askJson(writeRequest(1, second, "Exif.Image.Make", "Second")).value("ok", false));
        }

        const ToolRun dump = runTool({"dump", io::toUtf8(tiff_), io::toUtf8(second)});
        EXPECT_TRUE(dump.exited);
        EXPECT_EQ(dump.exitCode, 0);
        ASSERT_EQ(dump.lines.size(), 2u);

        Server server;
        ASSERT_TRUE(server.started());
        EXPECT_EQ(dump.lines[0], server.ask(readRequest(0, tiff_)));
        EXPECT_EQ(dump.lines[1], server.ask(readRequest(1, second)));
        EXPECT_NE(dump.lines[0], dump.lines[1]);
    }

    TEST_F(MetadataUtilToolTest, dumpOfAMissingFilePrintsAFailureLineInItsPlaceAndExitsOne)
    {
        const ToolRun dump = runTool({"dump", io::toUtf8(tiff_), io::toUtf8(missing_), io::toUtf8(text_), io::toUtf8(tiff_)});
        EXPECT_TRUE(dump.exited);
        EXPECT_EQ(dump.exitCode, 1);
        ASSERT_EQ(dump.lines.size(), 4u) << "a failed file still prints a line";

        std::vector<nlohmann::json> lines;
        for (const auto &line : dump.lines)
            lines.push_back(nlohmann::json::parse(line, nullptr, false));
        for (size_t i = 0; i < lines.size(); i++)
        {
            ASSERT_TRUE(lines[i].is_object()) << i;
            EXPECT_EQ(lines[i].value("id", int64_t(-1)), static_cast<int64_t>(i));
        }
        EXPECT_TRUE(lines[0].value("ok", false));
        EXPECT_FALSE(lines[1].value("ok", true));
        EXPECT_EQ(lines[1].value("error", ""), "open");
        EXPECT_FALSE(lines[2].value("ok", true));
        EXPECT_EQ(lines[2].value("error", ""), "exiv2");
        EXPECT_TRUE(lines[3].value("ok", false)) << "the files after a failure are still read";
    }

    // ------------------------------------------------------------------ a damaged XMP packet

    using namespace testimage;

    const std::string kDjiDeclaration = " xmlns:drone-dji=\"http://www.dji.com/drone-dji/1.0/\"";
    const std::string kXmpDeclaration = " xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"";
    const std::string kMoreDeclarations = " xmlns:dc=\"http://purl.org/dc/elements/1.1/\""
                                          " xmlns:xmpGImg=\"http://ns.adobe.com/xap/1.0/g/img/\"";

    // The properties of the intact packet that a recovery may give back, in the order of the packet: the
    // simple values (text only, in an attribute or in an element). The packet also has a list, a language
    // alternative and two nested resources, which it must not give.
    const std::vector<std::string> kSimpleKeys = {
        "Xmp.drone-dji.AbsoluteAltitude", "Xmp.drone-dji.RelativeAltitude", "Xmp.drone-dji.GimbalRollDegree",
        "Xmp.drone-dji.GimbalYawDegree",  "Xmp.drone-dji.GimbalPitchDegree", "Xmp.drone-dji.FlightYawDegree",
        "Xmp.xmp.CreatorTool",            "Xmp.xmp.Label",                   "Xmp.xmp.Rating",
        "Xmp.xmp.Nickname"};

    const std::string kIntactPacket = xmpPacket(
        kDjiDeclaration + kXmpDeclaration + kMoreDeclarations,
        "\n drone-dji:AbsoluteAltitude=\"+198.31\""
        "\n drone-dji:RelativeAltitude=\"+100.00\""
        "\n drone-dji:GimbalRollDegree=\"+0.00\""
        "\n drone-dji:GimbalYawDegree=\"+117.30\""
        "\n drone-dji:GimbalPitchDegree=\"-90.00\""
        "\n drone-dji:FlightYawDegree=\"-63.30\""
        "\n xmp:CreatorTool=\"Acme &amp; Sons\""
        "\n xmp:Label=\"Red\"",
        "<xmp:Rating>3</xmp:Rating>\n"
        "<xmp:Nickname>Quarry</xmp:Nickname>\n"
        "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">A title</rdf:li></rdf:Alt></dc:title>\n"
        "<dc:subject><rdf:Bag><rdf:li>one</rdf:li><rdf:li>two</rdf:li></rdf:Bag></dc:subject>\n"
        "<xmp:Thumbnails><rdf:Alt><rdf:li rdf:parseType=\"Resource\"><xmpGImg:format>JPEG</xmpGImg:format>"
        "<xmpGImg:width>256</xmpGImg:width></rdf:li></rdf:Alt></xmp:Thumbnails>\n"
        "<xmp:Nested rdf:parseType=\"Resource\"><drone-dji:Inner>5</drone-dji:Inner></xmp:Nested>\n");

    std::string replaced(std::string text, const std::string &from, const std::string &to)
    {
        const size_t at = text.find(from);
        EXPECT_NE(at, std::string::npos) << "the packet has no '" << from << "'";
        if (at != std::string::npos)
            text.replace(at, from.size(), to);
        return text;
    }

    // Tests the packet of a file: the bytes the file holds, in each format that Exiv2 reads
    std::optional<std::string> packetInJpeg(const std::string &bytes)
    {
        const size_t at = bytes.find(kJpegXmpId);
        if (at < 2 || at == std::string::npos)
            return std::nullopt;
        const size_t length = (static_cast<uint8_t>(bytes[at - 2]) << 8) | static_cast<uint8_t>(bytes[at - 1]);
        if (length < 2 + kJpegXmpId.size() || at + length - 2 > bytes.size())
            return std::nullopt;
        return bytes.substr(at + kJpegXmpId.size(), length - 2 - kJpegXmpId.size());
    }

    uint32_t numberAt(const std::string &bytes, size_t at, int count, bool littleEndian)
    {
        uint32_t value = 0;
        for (int i = 0; i < count && at + i < bytes.size(); i++)
            value |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + i])) << (8 * (littleEndian ? i : count - 1 - i));
        return value;
    }

    std::optional<std::string> packetInTiff(const std::string &bytes)
    {
        if (bytes.size() < 8)
            return std::nullopt;
        const bool little = bytes[0] == 'I';
        const size_t ifd = numberAt(bytes, 4, 4, little);
        const size_t entries = numberAt(bytes, ifd, 2, little);
        for (size_t i = 0; i < entries; i++)
        {
            const size_t entry = ifd + 2 + 12 * i;
            if (entry + 12 > bytes.size() || numberAt(bytes, entry, 2, little) != 700)
                continue;
            const size_t count = numberAt(bytes, entry + 4, 4, little);
            const size_t at = count <= 4 ? entry + 8 : numberAt(bytes, entry + 8, 4, little);
            if (at + count > bytes.size())
                return std::nullopt;
            return bytes.substr(at, count);
        }
        return std::nullopt;
    }

    std::optional<std::string> packetInWebp(const std::string &bytes)
    {
        for (size_t at = 12; at + 8 <= bytes.size();)
        {
            const size_t length = numberAt(bytes, at + 4, 4, true);
            if (bytes.compare(at, 4, "XMP ") == 0 && at + 8 + length <= bytes.size())
                return bytes.substr(at + 8, length);
            at += 8 + length + (length & 1);
        }
        return std::nullopt;
    }

    std::optional<std::string> packetInPng(const std::string &bytes)
    {
        for (size_t at = 8; at + 12 <= bytes.size();)
        {
            const size_t length = numberAt(bytes, at, 4, false);
            if (at + 12 + length > bytes.size())
                return std::nullopt;
            if (bytes.compare(at + 4, 4, "iTXt") == 0 && bytes.compare(at + 8, kPngXmpKeyword.size(), kPngXmpKeyword) == 0)
            {
                const std::string data = bytes.substr(at + 8, length);
                const bool compressed = data[kPngXmpKeyword.size() + 1] == 1;
                const size_t languageEnd = data.find('\0', kPngXmpKeyword.size() + 3);
                const size_t translatedEnd = languageEnd == std::string::npos ? languageEnd : data.find('\0', languageEnd + 1);
                if (translatedEnd == std::string::npos)
                    return std::nullopt;
                const std::string text = data.substr(translatedEnd + 1);
                if (!compressed)
                    return text;
                std::string inflated(1 << 20, '\0');
                uLongf size = inflated.size();
                if (uncompress(reinterpret_cast<Bytef *>(inflated.data()), &size, reinterpret_cast<const Bytef *>(text.data()),
                               text.size()) != Z_OK)
                    return std::nullopt;
                return inflated.substr(0, size);
            }
            at += 12 + length;
        }
        return std::nullopt;
    }

    std::string readBytes(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    struct ImageFormat
    {
        const char *name;
        const char *extension;
        std::function<std::string(const std::string &jpeg, const std::string &packet)> build;
        std::function<std::optional<std::string>(const std::string &bytes)> packetOf;
    };

    const std::vector<ImageFormat> &imageFormats()
    {
        static const std::vector<ImageFormat> formats = {
            {"JPEG", ".jpg", [](const std::string &jpeg, const std::string &packet) { return jpegWithPacket(jpeg, packet); },
             packetInJpeg},
            {"TIFF", ".tif", [](const std::string &, const std::string &packet) { return tiffWithPacket(packet); }, packetInTiff},
            {"PNG", ".png", [](const std::string &, const std::string &packet) { return pngWithPacket(packet); }, packetInPng},
            {"WebP", ".webp", [](const std::string &, const std::string &packet) { return webpWithPacket(packet); },
             packetInWebp}};
        return formats;
    }

    std::map<std::string, nlohmann::json> tagsByKey(const nlohmann::json &list)
    {
        std::map<std::string, nlohmann::json> tags;
        for (const auto &tag : list)
            tags.emplace(tag.value("k", ""), tag);
        return tags;
    }

    class MetadataUtilToolDamagedPacket : public MetadataUtilToolTest
    {
      protected:
        // A real JPEG that has an EXIF tag, so a read says whether the EXIF tags survive
        const std::string &jpeg(Server &server)
        {
            if (jpeg_.empty())
            {
                const fs::path file = area_->getPath("base.jpg");
                testutils::writeJpeg(file, 16, 16);
                EXPECT_TRUE(server.askJson(writeRequest(1, file, "Exif.Image.Make", "Acme")).value("ok", false));
                jpeg_ = readBytes(file);
            }
            return jpeg_;
        }

        fs::path make(Server &server, const ImageFormat &format, const std::string &packet, const std::string &name = "photo")
        {
            const fs::path file = area_->getPath(name + format.extension);
            writeFile(file, format.build(jpeg(server), packet));
            return file;
        }

        // What the file says: the response of a read that must be ok
        nlohmann::json read(Server &server, const fs::path &file)
        {
            auto reply = server.askJson(readRequest(9, file));
            EXPECT_TRUE(reply.value("ok", false)) << reply.dump().substr(0, 300);
            return reply;
        }

      private:
        std::string jpeg_;
    };

    TEST_F(MetadataUtilToolDamagedPacket, aDamagedPacketGivesEverySimpleValueThatTheDamageSparesAsTheIntactReadGivesIt)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const ImageFormat &jpegFormat = imageFormats().front();

        const auto intactReply = read(server, make(server, jpegFormat, kIntactPacket, "intact"));
        EXPECT_FALSE(intactReply.contains("xmpDamaged"));
        const auto intact = tagsByKey(intactReply["xmp"]);
        for (const auto &key : kSimpleKeys)
        {
            ASSERT_TRUE(intact.count(key)) << key;
            EXPECT_EQ(intact.at(key)["t"], "XmpText") << key;
        }

        struct Damage
        {
            const char *name;
            std::function<std::string(const std::string &)> change;
            std::set<std::string> lost;      // the simple values that are not given
            std::set<std::string> mayBeLost; // and those that the rest of the damaged text may take with them
        };
        const std::string yaw = "\n drone-dji:GimbalYawDegree=\"+117.30\"";
        const std::vector<Damage> damages = {
            {"misspelled closing tag", [](const std::string &p) { return replaced(p, "</xmp:Nickname>", "</xmp:Nickame>"); }, {}, {}},
            {"bare ampersand", [](const std::string &p) { return replaced(p, "Acme &amp; Sons", "Acme & Sons"); }, {}, {}},
            {"less-than sign in a value", [](const std::string &p) { return replaced(p, "\"Red\"", "\"Re<d\""); },
             {"Xmp.xmp.Label"}, {}},
            {"missing closing quote of the yaw", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+117.30"); },
             {"Xmp.drone-dji.GimbalYawDegree", "Xmp.drone-dji.GimbalPitchDegree"}, {}},
            {"missing opening quote of the yaw", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=+117.30\""); },
             {"Xmp.drone-dji.GimbalYawDegree"}, {}},
            {"quote inside a number", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+11\"7.30\""); },
             {"Xmp.drone-dji.GimbalYawDegree"}, {"Xmp.drone-dji.GimbalPitchDegree"}},
            {"stray quote between two attributes", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+117.30\" nail\""); },
             {"Xmp.drone-dji.GimbalYawDegree"}, {}},
            {"unquoted value after a missing closing quote",
             [&](const std::string &p) {
                 // Well formed XML as it stands (the yaw would hold the next attribute): damaged by the closing tag
                 return replaced(replaced(replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+117.30"), "GimbalPitchDegree=\"-90.00\"",
                                          "GimbalPitchDegree=-90.00\""),
                                 "</xmp:Nickname>", "</xmp:Nickame>");
             },
             {"Xmp.drone-dji.GimbalYawDegree", "Xmp.drone-dji.GimbalPitchDegree"}, {}},
            {"wrapper of the old name",
             [](const std::string &p) {
                 return replaced(replaced(replaced(p, "<x:xmpmeta", "<x:xapmeta"), "</x:xmpmeta>", "</x:xapmeta>"), "</xmp:Nickname>",
                                 "</xmp:Nickame>");
             },
             {}, {}},
            // A value ends before "/>" and not before a bare '/' or a '?'
            {"bare slash after a closing quote", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+11\"/7.30\""); },
             {"Xmp.drone-dji.GimbalYawDegree"}, {"Xmp.drone-dji.GimbalPitchDegree"}},
            {"question mark after a closing quote", [&](const std::string &p) { return replaced(p, yaw, "\n drone-dji:GimbalYawDegree=\"+11\"?7.30\""); },
             {"Xmp.drone-dji.GimbalYawDegree"}, {"Xmp.drone-dji.GimbalPitchDegree"}},
            {"junk in the start tag of a property element",
             [](const std::string &p) { return replaced(p, "<xmp:Rating>3</xmp:Rating>", "<xmp:Rating 45.1>3</xmp:Rating>"); },
             {"Xmp.xmp.Rating"}, {}},
            {"misspelled end tag of the description",
             [](const std::string &p) { return replaced(p, "</rdf:Description>", "</rfd:Description>"); }, {}, {}},
            {"end tag of the description without its colon",
             [](const std::string &p) { return replaced(p, "</rdf:Description>", "</rdfDescription>"); }, {}, {}},
            {"lost start tag and misspelled end tag of the description",
             [](const std::string &p) {
                 return replaced(replaced(p, "<xmp:Nested rdf:parseType=\"Resource\">", ""), "</rdf:Description>", "</rfd:Description>");
             },
             {}, {"Xmp.xmp.Rating", "Xmp.xmp.Nickname"}},
            {"duplicate attribute with another value", [&](const std::string &p) { return replaced(p, yaw, yaw + "\n drone-dji:GimbalYawDegree=\"+5.00\""); },
             {}, {}},
            {"undeclared prefix", [](const std::string &p) { return replaced(p, kXmpDeclaration, ""); }, {}, {}},
            {"missing xmlns:drone-dji", [](const std::string &p) { return replaced(p, kDjiDeclaration, ""); }, {}, {}},
            {"control character in a value", [](const std::string &p) { return replaced(p, "Quarry", "Qua\x01rry"); },
             {"Xmp.xmp.Nickname"}, {}},
            {"NUL byte between two attributes", [&](const std::string &p) { return replaced(p, yaw, yaw + std::string(1, '\0')); },
             {}, {}},
            {"byte that is not UTF-8 in a value", [](const std::string &p) { return replaced(p, "\"Red\"", "\"R\xC3\x28" "d\""); },
             {"Xmp.xmp.Label"}, {}},
            {"packet cut in the middle of the attributes",
             [](const std::string &p) { return p.substr(0, p.find("GimbalYawDegree=\"+11") + std::string("GimbalYawDegree=\"+11").size()); },
             {"Xmp.drone-dji.GimbalYawDegree", "Xmp.drone-dji.GimbalPitchDegree", "Xmp.drone-dji.FlightYawDegree", "Xmp.xmp.CreatorTool",
              "Xmp.xmp.Label", "Xmp.xmp.Rating", "Xmp.xmp.Nickname"},
             {}},
            {"text after the end of the packet", [](const std::string &p) { return p + "\nrubbish <b>after</b> the end"; }, {}, {}},
            // The packet has a list, a language alternative and a nested resource, whatever the damage
            {"list and nested resource", [](const std::string &p) { return replaced(p, "</xmp:Rating>", "</xmp:Ratin>"); }, {}, {}},
            {"lost start tag of a nested resource",
             [](const std::string &p) { return replaced(p, "<xmp:Nested rdf:parseType=\"Resource\">", ""); }, {},
             // The stray end tag may make the siblings before it unclear: they may be lost, never the nested value
             {"Xmp.xmp.Rating", "Xmp.xmp.Nickname"}}};

        for (const auto &damage : damages)
        {
            SCOPED_TRACE(damage.name);
            const auto reply = read(server, make(server, jpegFormat, damage.change(kIntactPacket), "damaged"));
            ASSERT_TRUE(reply.value("ok", false));
            EXPECT_EQ(reply.value("xmpDamaged", false), true);
            EXPECT_TRUE(tagsByKey(reply["exif"]).count("Exif.Image.Make")) << "the EXIF tags are given too";

            const auto recovered = tagsByKey(reply["xmp"]);
            for (const auto &[key, tag] : recovered)
            {
                ASSERT_TRUE(intact.count(key) && std::count(kSimpleKeys.begin(), kSimpleKeys.end(), key)) << "not a simple value: " << key;
                EXPECT_EQ(tag, intact.at(key)) << key;
                EXPECT_FALSE(damage.lost.count(key)) << key << " is damaged: it must not be given";
            }
            for (const auto &key : kSimpleKeys)
            {
                const bool spared = !damage.lost.count(key) && !damage.mayBeLost.count(key);
                if (spared)
                {
                    EXPECT_TRUE(recovered.count(key)) << key << " is lost";
                }
            }
        }
    }

    TEST_F(MetadataUtilToolDamagedPacket, aLineBreakInAnAttributeValueIsOneSpaceAsInTheIntactRead)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const ImageFormat &jpegFormat = imageFormats().front();
        const std::string withBreak = replaced(kIntactPacket, "\"Red\"", "\"Red\r\nBlue\"");

        const auto intact = tagsByKey(read(server, make(server, jpegFormat, withBreak, "intact"))["xmp"]);
        ASSERT_TRUE(intact.count("Xmp.xmp.Label"));
        ASSERT_EQ(intact.at("Xmp.xmp.Label")["s"], "Red Blue");

        const auto reply = read(server, make(server, jpegFormat, replaced(withBreak, "</xmp:Nickname>", "</xmp:Nickame>")));
        ASSERT_TRUE(reply.value("xmpDamaged", false));
        const auto recovered = tagsByKey(reply["xmp"]);
        ASSERT_TRUE(recovered.count("Xmp.xmp.Label"));
        EXPECT_EQ(recovered.at("Xmp.xmp.Label"), intact.at("Xmp.xmp.Label"));
    }

    TEST_F(MetadataUtilToolDamagedPacket, aWriteKeepsTheBytesOfTheDamagedPacketInEveryFormatAndTheTagsOfAValidOne)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const std::string damaged = replaced(kIntactPacket, "</xmp:Nickname>", "</xmp:Nickame>");

        for (const auto &format : imageFormats())
        {
            const auto intactBefore = read(server, make(server, format, kIntactPacket, "intact"));
            const auto intact = tagsByKey(intactBefore["xmp"]);

            // The bytes before the first '<' (a byte order mark) belong to the packet too
            for (const std::string &prefix : {std::string(), std::string("\xEF\xBB\xBF")})
            {
                SCOPED_TRACE(std::string(format.name) + (prefix.empty() ? "" : " with a byte order mark"));
                const std::string packet = prefix + damaged;
                const fs::path file = make(server, format, packet);
                ASSERT_EQ(format.packetOf(readBytes(file)), packet) << "the test file holds the packet";

                const auto before = read(server, file);
                EXPECT_TRUE(before.value("xmpDamaged", false));
                EXPECT_FALSE(before["xmp"].empty());

                const auto written = server.askJson(writeRequest(2, file, "Exif.GPSInfo.GPSLatitudeRef", "N"));
                ASSERT_TRUE(written.value("ok", false)) << written.dump().substr(0, 300);

                const std::optional<std::string> kept = format.packetOf(readBytes(file));
                ASSERT_TRUE(kept.has_value()) << "the packet is gone";
                EXPECT_TRUE(*kept == packet) << "the packet bytes changed";

                const auto after = read(server, file);
                EXPECT_TRUE(tagsByKey(after["exif"]).count("Exif.GPSInfo.GPSLatitudeRef"));
                EXPECT_EQ(after.value("xmpDamaged", false), true);
                EXPECT_EQ(after["xmp"], before["xmp"]);
            }

            // A valid packet: the write changes nothing of its tags
            const fs::path file = make(server, format, kIntactPacket);
            const auto before = read(server, file);
            ASSERT_TRUE(server.askJson(writeRequest(3, file, "Exif.GPSInfo.GPSLatitudeRef", "N")).value("ok", false));
            const auto after = read(server, file);
            EXPECT_EQ(after["xmp"], before["xmp"]) << format.name;
            EXPECT_FALSE(after.contains("xmpDamaged")) << format.name;
            EXPECT_TRUE(tagsByKey(after["exif"]).count("Exif.GPSInfo.GPSLatitudeRef")) << format.name;
        }
    }

    TEST_F(MetadataUtilToolDamagedPacket, aPacketThatIsEmptyOrMissingIsNotDamaged)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const std::string empty = xmpPacket("", "", "");
        for (const auto &format : imageFormats())
        {
            const auto reply = read(server, make(server, format, empty));
            EXPECT_FALSE(reply.contains("xmpDamaged")) << format.name;
            EXPECT_TRUE(reply["xmp"].empty()) << format.name;
        }
        for (const fs::path &file : {tiff_, make(server, imageFormats().front(), "")})
        {
            const auto reply = read(server, file);
            EXPECT_FALSE(reply.contains("xmpDamaged")) << file;
            EXPECT_TRUE(reply["xmp"].empty()) << file;
        }
    }

    TEST_F(MetadataUtilToolDamagedPacket, theRecoveryExpandsNoEntityAndGivesNoMoreThanFourThousandAndNinetySixFields)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const ImageFormat &jpegFormat = imageFormats().front();

        // The entities of a DOCTYPE are text of the packet, whatever the XML parser would do with them
        const std::string doctype = "<!DOCTYPE rdf [<!ENTITY secret \"EXPANDED\"><!ENTITY twice \"&secret;&secret;\">]>\n";
        const std::string withEntities = replaced(kIntactPacket, "<x:xmpmeta", doctype + "<x:xmpmeta");
        const auto reply = read(server, make(server, jpegFormat, replaced(withEntities, "\"Red\"", "\"&twice;&secret;\"")));
        EXPECT_TRUE(reply.value("xmpDamaged", false));
        EXPECT_TRUE(tagsByKey(reply["xmp"]).count("Xmp.xmp.Rating")) << "the rest of the packet is read";
        EXPECT_EQ(reply.dump().find("EXPANDED"), std::string::npos);

        // A packet of 10,000 properties (too big for a JPEG segment, so in a TIFF)
        std::string attributes;
        for (int i = 0; i < 10000; i++)
            attributes += "\n xmp:A" + std::to_string(i) + "=\"" + std::to_string(i) + "\"";
        const std::string big = xmpPacket(kXmpDeclaration, attributes, "<xmp:Nickname>Quarry</xmp:Nickname>\n") + "</oops>";
        const auto many = read(server, make(server, imageFormats()[1], big));
        EXPECT_TRUE(many.value("xmpDamaged", false));
        EXPECT_GT(many["xmp"].size(), 0u);
        EXPECT_LE(many["xmp"].size(), 4096u);
        EXPECT_TRUE(server.askJson(readRequest(10, tiff_)).value("ok", false)) << "still served";
    }

    TEST_F(MetadataUtilToolDamagedPacket, aWrongNamespaceInADamagedPacketDoesNotChangeTheNextReadOfTheProcess)
    {
        Server server;
        ASSERT_TRUE(server.started());
        const ImageFormat &jpegFormat = imageFormats().front();
        const fs::path intact = make(server, jpegFormat, kIntactPacket, "intact");
        const std::string wrongUri = replaced(kIntactPacket, "http://www.dji.com/drone-dji/1.0/", "http://example.org/not-dji/");

        const auto damaged = read(server, make(server, jpegFormat, replaced(wrongUri, "</xmp:Nickname>", "</xmp:Nickame>"), "wrong"));
        ASSERT_TRUE(damaged.value("xmpDamaged", false));
        EXPECT_TRUE(tagsByKey(damaged["xmp"]).count("Xmp.drone-dji.GimbalYawDegree"));

        const std::string second = server.ask(readRequest(11, intact));
        Server fresh;
        ASSERT_TRUE(fresh.started());
        EXPECT_EQ(second, fresh.ask(readRequest(11, intact)));
    }

} // namespace
