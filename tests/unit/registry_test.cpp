/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "authmanager.h"
#include "registry_client.h"
#include "test.h"
#include "testarea.h"
#include "registryutils.h"
#include "constants.h"
#include "exceptions.h"

namespace
{

    using namespace ddb;

    TEST(registryErrorMessage, ProblemDetailsAndLegacyBodies)
    {
        // RFC 9457 ProblemDetails: detail first, then title
        EXPECT_EQ(RegistryUtils::errorMessage(
                      R"({"type":"t","title":"Conflict","status":409,"detail":"Destination exists","noRetry":true})"),
                  "Destination exists");
        EXPECT_EQ(RegistryUtils::errorMessage(R"({"title":"Forbidden","status":403})"), "Forbidden");
        // Legacy body
        EXPECT_EQ(RegistryUtils::errorMessage(R"({"error":"Invalid credentials","noRetry":true})"),
                  "Invalid credentials");
        // No message: not JSON, not an object, no known field
        EXPECT_EQ(RegistryUtils::errorMessage("<html>502 Bad Gateway</html>"), "");
        EXPECT_EQ(RegistryUtils::errorMessage("[1,2]"), "");
        EXPECT_EQ(RegistryUtils::errorMessage(R"({"status":500})"), "");
    }

    // A request that got no HTTP response has status 0 and a transport error: the CLI said
    // "Login failed: host returned 0"
    HttpResponse transportFailure(HttpTransportError kind, const std::string &message)
    {
        HttpResponse res;
        res.status = 0;
        res.transport = kind;
        res.transportMessage = message;
        return res;
    }

    TEST(registryTransportError, NamesTheUrlAndTheReason)
    {
        EXPECT_EQ(RegistryUtils::transportError(
                      transportFailure(HttpTransportError::CouldNotConnect, "Failed to connect to host port 1"),
                      "http://host:1"),
                  "could not connect to http://host:1: Failed to connect to host port 1");

        // Not a connection problem: the server may be there
        EXPECT_EQ(RegistryUtils::transportError(
                      transportFailure(HttpTransportError::Other, "Operation timed out"), "https://slow"),
                  "request to https://slow failed: Operation timed out");

        EXPECT_EQ(RegistryUtils::transportError(transportFailure(HttpTransportError::Other, ""), "https://tls"),
                  "request to https://tls failed: unknown error");

        // None when the server answered, whatever the status
        for (const long status : {200L, 500L})
        {
            HttpResponse res;
            res.status = status;
            EXPECT_EQ(RegistryUtils::transportError(res, "http://host"), "") << status;
        }
    }

    TEST(registryNoRetry, ReadsTheFlagOfAnErrorBody)
    {
        EXPECT_TRUE(RegistryUtils::noRetry(R"({"title":"Quota","status":507,"noRetry":true})"));
        EXPECT_FALSE(RegistryUtils::noRetry(R"({"title":"Busy","status":503,"noRetry":false})"));
        EXPECT_FALSE(RegistryUtils::noRetry(R"({"title":"Busy","status":503})"));
        EXPECT_FALSE(RegistryUtils::noRetry(R"({"noRetry":"true"})"));
        EXPECT_FALSE(RegistryUtils::noRetry("<html>502</html>"));
        EXPECT_FALSE(RegistryUtils::noRetry(""));
    }

    // Nothing listens on port 1 of the loopback interface: the connection is refused at once
    constexpr const char *UnreachableRegistry = "http://127.0.0.1:1";

    // The real client (cpr), with nothing faked: the connection error reaches the user's message.
    // The retries of the network policy run (three attempts) but do not wait here: the sleeper
    // is replaced.
    RegistryDeps noWaitDeps()
    {
        RegistryDeps deps;
        deps.sleep = [](std::chrono::milliseconds) {};
        return deps;
    }

    TEST(registryTransportError, LoginToAnUnreachableServer)
    {
        TestArea ta(TEST_NAME, true);
        AuthManager store(ta.getPath("auth.json"));
        auto deps = noWaitDeps();
        deps.credentials = &store;
        RegistryClient registry(UnreachableRegistry, true, deps);
        try
        {
            registry.login("user", "password");
            FAIL() << "the login of an unreachable server succeeded";
        }
        catch (const RegistryException &e)
        {
            const std::string message = e.what();
            EXPECT_NE(message.find("Login failed: could not connect to http://127.0.0.1:1: "), std::string::npos)
                << message;
            EXPECT_EQ(message.find("host returned 0"), std::string::npos) << message;
        }
    }

    TEST(parseTag, Normal)
    {
        auto s = RegistryUtils::parseTag("test:3000/myorg/myds");
        EXPECT_STREQ(s.registryUrl.c_str(), "https://test:3000");
        EXPECT_STREQ(s.organization.c_str(), "myorg");
        EXPECT_STREQ(s.dataset.c_str(), "myds");

        s = RegistryUtils::parseTag("test/myorg/myds", true);
        EXPECT_STREQ(s.registryUrl.c_str(), "http://test");

        s = RegistryUtils::parseTag("myorg/myds");
        EXPECT_STREQ(s.registryUrl.c_str(), "https://" DEFAULT_REGISTRY);
        EXPECT_STREQ(s.organization.c_str(), "myorg");
        EXPECT_STREQ(s.dataset.c_str(), "myds");
    }

    TEST(parseTag, TheServerIsReadLikeTheClientReadsIt)
    {
        EXPECT_STREQ(RegistryUtils::parseTag("http://test:8080/myorg/myds").registryUrl.c_str(), "http://test:8080");
        EXPECT_STREQ(RegistryUtils::parseTag("https://test:443/some/path/myorg/myds").registryUrl.c_str(), "https://test");
        EXPECT_STREQ(RegistryUtils::parseTag("http://test:443/myorg/myds").registryUrl.c_str(), "http://test:443");

        // a scheme the client does not speak was "https://ftp://test"
        for (const char *tag : {"ftp://test/myorg/myds", "file://test/myorg/myds", "ssh://test:22/myorg/myds"})
            EXPECT_THROW(RegistryUtils::parseTag(tag), InvalidArgsException) << tag;
    }

    // The address of a Hub page is a tag: the organization and the dataset follow the first
    // segment "r", and the folder, the query and the hash are not part of the tag
    TEST(parseTag, AHubAddressIsReadLikeATag)
    {
        const auto expectTag = [](const std::string &tag, const std::string &url) {
            const auto s = RegistryUtils::parseTag(tag);
            EXPECT_STREQ(s.registryUrl.c_str(), url.c_str()) << tag;
            EXPECT_STREQ(s.organization.c_str(), "odm") << tag;
            EXPECT_STREQ(s.dataset.c_str(), "wietrznia") << tag;
        };

        const std::string hub = "https://hub.example.org";
        expectTag(hub + "/r/odm/wietrznia", hub);
        expectTag(hub + "/r/odm/wietrznia/", hub);
        expectTag(hub + "/r/odm/wietrznia/files/images", hub);
        expectTag(hub + "/r/odm/wietrznia/files/Images/2024%20flight/", hub);
        expectTag(hub + "/r/odm/wietrznia/files/a%23b/c%3Fd/100%25/gi%C3%A0 Z", hub);
        expectTag(hub + "/r/odm/wietrznia/files/r/aa/bb", hub);
        expectTag(hub + "/r/odm/wietrznia/files/r", hub);
        expectTag(hub + "/r/odm/wietrznia/view/aW1hZ2Vz/map?embed=1", hub);
        expectTag(hub + "/r/odm/wietrznia?tab=tasks", hub);
        expectTag(hub + "/r/odm/wietrznia#item-3", hub);
        expectTag(hub + "/r/odm/wietrznia/files/images?tab=tasks#path=/r/a/b", hub);
        expectTag(" HTTPS://Hub.Example.Org/R/ODM/Wietrznia/Files/Images ", hub);
        expectTag("http://localhost:7000/r/odm/wietrznia/files/images", "http://localhost:7000");
        expectTag("https://hub.example.org:443/r/odm/wietrznia", hub);

        // no scheme: the server is read as the server of a tag is read
        expectTag("hub.example.org/r/odm/wietrznia/files/images", RegistryUtils::normalizeUrl("hub.example.org"));
        expectTag("localhost:7000/r/odm/wietrznia?x=1", "https://localhost:7000");
        EXPECT_STREQ(RegistryUtils::parseTag("hub.example.org/r/odm/wietrznia", true).registryUrl.c_str(),
                     "http://hub.example.org");

        // not a Hub address: the tag as it was read before
        expectTag("odm/wietrznia", "https://" DEFAULT_REGISTRY);
        EXPECT_STREQ(RegistryUtils::parseTag("https://test:443/some/path/myorg/myds").organization.c_str(), "myorg");
        EXPECT_STREQ(RegistryUtils::parseTag("https://test:443/some/path/myorg/myds").dataset.c_str(), "myds");
        EXPECT_STREQ(RegistryUtils::parseTag("https://test:443/some/path/myorg/myds").registryUrl.c_str(),
                     "https://test");
    }

    // A Registry below a base path: the path is not part of the server, as for any tag
    TEST(parseTag, AHubAddressBelowABasePathIsReadLikeATag)
    {
        auto s = RegistryUtils::parseTag("https://ex.org/hub/r/odm/wietrznia/files/images");
        EXPECT_STREQ(s.organization.c_str(), "odm");
        EXPECT_STREQ(s.dataset.c_str(), "wietrznia");
        EXPECT_STREQ(s.registryUrl.c_str(), RegistryUtils::normalizeUrl("https://ex.org/hub").c_str());
        EXPECT_STREQ(s.registryUrl.c_str(), "https://ex.org");

        // Known limit: the first segment "r" after the host counts, also when it belongs to the
        // base path. The segment after it is read as the organization: a slug is an error for the
        // tag, a name that is a slug gives another dataset
        EXPECT_THROW(RegistryUtils::parseTag("https://h/a/r/b/odm/ds"), InvalidArgsException);
        s = RegistryUtils::parseTag("https://h/a/r/bb/odm/ds");
        EXPECT_STREQ(s.organization.c_str(), "bb");
        EXPECT_STREQ(s.dataset.c_str(), "odm");
        EXPECT_STREQ(s.registryUrl.c_str(), "https://h");
    }

    TEST(parseTag, AHubAddressWithoutADatasetIsRefused)
    {
        for (const char *tag : {"https://hub.example.org/r/odm", "https://hub.example.org/r/odm/",
                                "https://hub.example.org/r/odm?tab=tasks", "https://hub.example.org/r/",
                                "https://hub.example.org/r", "https://hub.example.org/r//wietrznia",
                                "https://hub.example.org/r/odm/wietrznia%20x/files",
                                "https://hub.example.org/r/Odm.x/wietrznia", "https://hub.example.org/r/odm/d"})
            EXPECT_THROW(RegistryUtils::parseTag(tag), InvalidArgsException) << tag;
    }

    // The query and the hash are cut only for a Hub address: the other tags keep their strict names
    TEST(parseTag, ATagThatIsNotAHubAddressRefusesAQueryAndAHash)
    {
        for (const char *tag : {"odm/wietrznia?tab=tasks", "odm/wietrznia#item-3", "odm/wietrznia?x=/r/a/b", "https://hub.example.org/odm/wietrznia?tab=tasks",
                                "https://hub.example.org/odm/wietrznia#x", "https://hub.example.org/files/images?x=1",
                                "r/odm/wietrznia?x=1", "/r/odm/wietrznia", "/r/odm/wietrznia/files/images",
                                "https:///r/odm/wietrznia"})
            EXPECT_THROW(RegistryUtils::parseTag(tag), InvalidArgsException) << tag;
    }

    // `ddb share -s <server>` makes "<server>//", and the default tag is "hub.dronedb.app//":
    // parseTag read both as an organization (or a dataset) that is empty
    TEST(parseShareTarget, AServerOnlyHasNoOrganizationAndNoDataset)
    {
        const auto expectServerOnly = [](const std::string &tag, const std::string &url) {
            const auto s = RegistryUtils::parseShareTarget(tag);
            EXPECT_EQ(s.registryUrl, url) << tag;
            EXPECT_TRUE(s.organization.empty()) << tag;
            EXPECT_TRUE(s.dataset.empty()) << tag;
            EXPECT_EQ(s.tagWithoutUrl(), "") << tag; // the Registry: the personal organization
        };
        expectServerOnly("http://localhost:5200//", "http://localhost:5200");
        expectServerOnly("hub.dronedb.app//", "https://hub.dronedb.app");
        expectServerOnly(DEFAULT_REGISTRY "//", "https://" DEFAULT_REGISTRY);
        expectServerOnly("//", "https://" DEFAULT_REGISTRY);
        expectServerOnly("localhost:5200//", "https://localhost:5200"); // no scheme: https, as normalizeUrl
        expectServerOnly("http://localhost:5200/", "http://localhost:5200");
        expectServerOnly("http://localhost:5200", "http://localhost:5200");
        expectServerOnly(" HTTP://LocalHost:5200/// ", "http://localhost:5200");

        const auto insecure = RegistryUtils::parseShareTarget("localhost:5200//", true);
        EXPECT_EQ(insecure.registryUrl, "http://localhost:5200");
    }

    TEST(parseShareTarget, ATagIsReadAsParseTagReadsIt)
    {
        auto s = RegistryUtils::parseShareTarget("http://localhost:5200/myorg/myds");
        EXPECT_EQ(s.registryUrl, "http://localhost:5200");
        EXPECT_EQ(s.tagWithoutUrl(), "myorg/myds");

        s = RegistryUtils::parseShareTarget("myorg/myds");
        EXPECT_EQ(s.registryUrl, "https://" DEFAULT_REGISTRY);
        EXPECT_EQ(s.tagWithoutUrl(), "myorg/myds");

        // The address of a Hub page, and the insecure flag
        s = RegistryUtils::parseShareTarget("https://hub.example.org/r/odm/wietrznia/files/r/aa/bb?tab=tasks#x");
        EXPECT_EQ(s.registryUrl, "https://hub.example.org");
        EXPECT_EQ(s.tagWithoutUrl(), "odm/wietrznia");
        s = RegistryUtils::parseShareTarget("hub.example.org/r/odm/wietrznia/files/images", true);
        EXPECT_EQ(s.registryUrl, "http://hub.example.org");
        EXPECT_EQ(s.tagWithoutUrl(), "odm/wietrznia");

        // A path is a tag, not a server, and keeps the errors of parseTag
        for (const char *tag : {"myorg", "localhost:5200", "http://localhost:5200/myorg/", "ftp://host//", "http:////",
                                "myorg/", "https://hub.example.org/r/odm", "odm/wietrznia?tab=tasks"})
            EXPECT_THROW(RegistryUtils::parseShareTarget(tag), InvalidArgsException) << tag;
    }

    // Push, pull and clone need a dataset: a server only is not a tag for them (clone would
    // write into the current folder)
    TEST(parseTag, AServerOnlyIsStillRefused)
    {
        for (const char *tag : {"http://localhost:5200//", "hub.dronedb.app//", "//", "http://localhost:5200",
                                "http://localhost:5200/"})
            EXPECT_THROW(RegistryUtils::parseTag(tag), InvalidArgsException) << tag;
    }

    TEST(normalizeUrl, OneSpellingForTheClientAndTheTag)
    {
        EXPECT_EQ(RegistryUtils::normalizeUrl(""), "https://" DEFAULT_REGISTRY);
        EXPECT_EQ(RegistryUtils::normalizeUrl("", true), "http://" DEFAULT_REGISTRY);
        EXPECT_EQ(RegistryUtils::normalizeUrl("host:3000"), "https://host:3000");
        EXPECT_EQ(RegistryUtils::normalizeUrl("host", true), "http://host");
        EXPECT_EQ(RegistryUtils::normalizeUrl("https://host/a/b/", false, false), "https://host");
        EXPECT_EQ(RegistryUtils::normalizeUrl("https://host/a/b/", false, true), "https://host/a/b");
        EXPECT_EQ(RegistryUtils::normalizeUrl("HTTPS://host"), "https://host");
        // an explicit scheme wins over the insecure flag
        EXPECT_EQ(RegistryUtils::normalizeUrl("https://host", true), "https://host");
        EXPECT_THROW(RegistryUtils::normalizeUrl("ftp://host"), InvalidArgsException);
        EXPECT_THROW(RegistryUtils::normalizeUrl("mailto://host"), InvalidArgsException);
    }

    TEST(parseTag, ValidNames)
    {
        const std::string longest(129, 'a');
        const std::vector<std::pair<std::string, std::string>> names = {
            {"0rg", "9dataset"},
            {"org_123-test", "ds_456-data"},
            {"a______", "b------"},
            {"ab", "cd"}, // the minimum length
            {longest, longest},
            {"abcdefghijklmnopqrstuvwxyz", "0123456789"}};
        for (const auto &[organization, dataset] : names)
        {
            const auto s = RegistryUtils::parseTag(organization + "/" + dataset);
            EXPECT_EQ(s.organization, organization);
            EXPECT_EQ(s.dataset, dataset);
        }
    }

    // The rules of the Registry for a slug. Uppercase letters are no error: a tag is read in lowercase
    TEST(parseTag, NamesOutsideTheRulesAreRefused)
    {
        const std::string tooLong(130, 'a');
        const std::vector<std::string> tags = {
            // the first character is a letter or a digit
            "_org/dataset", "org/_dataset", "-org/dataset", "org/-dataset",
            // then letters, digits, underscores and dashes
            "org.name/dataset", "org/data.set", "my org/dataset", "org/my dataset", "org@name/dataset",
            "org/dataset#123", "org$/dataset", "org/dataset%",
            // 2 to 129 characters
            "a/dataset", "org/b", tooLong + "/dataset", "org/" + tooLong,
            // both are required
            "/dataset", "org/", "/", "myorg"};
        for (const auto &tag : tags)
            EXPECT_THROW(RegistryUtils::parseTag(tag), InvalidArgsException) << tag;
    }

}
