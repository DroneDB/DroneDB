/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */

// The operations over a Registry (push, pull, clone, the share upload and the login
// they run behind) against a fake IHttpClient. Happy paths, and the failures that matter: a
// push that dies half way, a 401 (asks for credentials), a 403 (does not), a Registry that
// cannot be reached. No network, no sleeping, no prompt, no user profile.

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <utility>

#include "dataset_move.h"
#include "dbops.h"
#include "delta.h"
#include "delta_apply.h"
#include "exceptions.h"
#include "fake_http_client.h"
#include "gtest/gtest.h"
#include "mio.h"
#include "pushmanager.h"
#include "registry_auth.h"
#include "registry_ops.h"
#include "shareclient.h"
#include "shareservice.h"
#include "status.h"
#include "syncmanager.h"
#include "tagmanager.h"
#include "test.h"
#include "testarea.h"
#include "utils.h"

namespace
{
    using namespace ddb;
    using fake::jsonReply;
    using fake::problem;
    using fake::reply;
    using fake::transportFailure;

    constexpr const char *Url = "https://registry.test";
    constexpr const char *Tag = "https://registry.test/org/ds";
    const TagComponents Dataset{Url, "org", "ds"};
    const TagComponents OtherDataset{Url, "org", "other"}; // of the same Registry

    std::string slurp(const fs::path &p)
    {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

    // Answers with a queue of credentials, and counts how often it was asked
    class ScriptedCredentials : public CredentialProvider
    {
        std::vector<AuthCredentials> answers;

    public:
        int asked = 0;
        std::vector<std::string> askedFor;
        bool refuse = false;

        explicit ScriptedCredentials(std::vector<AuthCredentials> script = {}) : answers(std::move(script)) {}

        AuthCredentials credentialsFor(const std::string &registryUrl) override
        {
            asked++;
            askedFor.push_back(registryUrl);
            if (refuse)
                throw AuthException("not interactive");
            if (answers.empty())
                return AuthCredentials();
            auto next = answers.front();
            if (answers.size() > 1)
                answers.erase(answers.begin());
            return next;
        }
    };

    // The Registry of a test: a fake network that accepts alice/pw
    struct RegistryFixture
    {
        TestArea ta;
        fake::Network net;

        explicit RegistryFixture(const std::string &name) : ta(name, true), net(ta.getPath("auth.json"))
        {
            net.http.on("POST", "/users/authenticate", jsonReply({{"token", "tok-1"}, {"expires", net.now + 3600}}));
            // The probe of a login without saved credentials (RegistryClient::expectReachable)
            net.http.on("GET", "/sys/version", jsonReply({{"version", "3.0.0"}}));
        }

        // The requests sent, as "METHOD /path"
        std::vector<std::string> sent() const
        {
            std::vector<std::string> sequence;
            for (const auto &c : net.http.calls)
                sequence.push_back(c.method + " " + c.path.substr(std::string(Url).size()));
            return sequence;
        }

        // Logs in as alice: the client of the tests below
        RegistryClient loggedIn()
        {
            RegistryClient client(Url, true, net.deps());
            client.login("alice", "pw");
            net.http.calls.clear();
            return client;
        }
    };

    // =============================================================== withAuthenticatedRegistry

    struct AuthFixture : RegistryFixture
    {
        int runs = 0;
        explicit AuthFixture(const std::string &name) : RegistryFixture(name) {}

        void run(CredentialProvider &provider, const std::function<void(RegistryClient &)> &fn,
                 const AuthenticationOptions &options = {})
        {
            withAuthenticatedRegistry(Url, true, provider, [&](RegistryClient &c) { runs++; fn(c); }, options, net.deps());
        }
    };

    TEST(WithAuthenticatedRegistry, SavedCredentialsLogInWithoutAsking)
    {
        AuthFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider;
        f.run(provider, [&](RegistryClient &c) { EXPECT_EQ(c.getAuthToken(), "tok-1"); });
        EXPECT_EQ(provider.asked, 0);
        EXPECT_EQ(f.runs, 1);
        EXPECT_EQ(f.sent(), std::vector<std::string>{"POST /users/authenticate"}); // no probe: nobody is asked
    }

    // Nothing saved: the server is asked first whether it answers, then the user
    TEST(WithAuthenticatedRegistry, WithoutSavedCredentialsTheRegistryIsProbedBeforeTheProviderIsAsked)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        f.run(provider, [](RegistryClient &) {});
        EXPECT_EQ(f.sent(), (std::vector<std::string>{"GET /sys/version", "POST /users/authenticate"}));
        const auto probe = f.net.http.callsTo("GET", "/sys/version").at(0);
        EXPECT_TRUE(probe.request.headers.empty()); // no token
        EXPECT_GT(probe.request.limits.connect, std::chrono::milliseconds(0));

        // Any answer is an answer: a Registry without the route still answers
        AuthFixture g(TEST_NAME + std::string("-404"));
        g.net.http.on("GET", "/sys/version", problem(404, "Not Found"));
        ScriptedCredentials typed({AuthCredentials("alice", "pw")});
        g.run(typed, [](RegistryClient &) {});
        EXPECT_EQ(typed.asked, 1);
        EXPECT_EQ(g.runs, 1);
    }

    // A Registry that does not answer fails at once, with the transport error: no question, no
    // retry, no wait. Whatever the reason (refused, unresolvable, a connect timeout, a failed TLS
    // handshake), the probe got no answer: "could not connect"
    TEST(WithAuthenticatedRegistry, AnUnreachableRegistryWithoutSavedCredentialsFailsBeforeAnyQuestion)
    {
        const std::vector<std::pair<HttpTransportError, std::string>> failures = {
            {HttpTransportError::CouldNotConnect, "Connection refused"},
            {HttpTransportError::CouldNotConnect, "Could not resolve host: registry.test"},
            {HttpTransportError::Other, "Connection timed out after 10001 milliseconds"},
            {HttpTransportError::Other, "SSL peer certificate or SSH remote key was not OK"},
        };
        for (size_t i = 0; i < failures.size(); i++)
        {
            const auto &[kind, reason] = failures[i];
            AuthFixture f(TEST_NAME + std::to_string(i));
            f.net.http.on("GET", "/sys/version", transportFailure(kind, reason));
            ScriptedCredentials provider({AuthCredentials("alice", "pw")});
            try
            {
                f.run(provider, [](RegistryClient &) {});
                FAIL() << "the operation ran against an unreachable registry";
            }
            catch (const AuthException &e)
            {
                FAIL() << "an unreachable registry is not a refusal: " << e.what();
            }
            catch (const RegistryException &e)
            {
                EXPECT_EQ(std::string(e.what()), "could not connect to https://registry.test: " + reason);
            }
            EXPECT_EQ(provider.asked, 0) << reason;
            EXPECT_EQ(f.runs, 0) << reason;
            EXPECT_EQ(f.sent(), std::vector<std::string>{"GET /sys/version"}) << reason;
            EXPECT_TRUE(f.net.sleeps.empty()) << reason;
        }
    }

    // clone: the first request is the operation itself, which reaches the server anyway
    TEST(WithAuthenticatedRegistry, AnonymousFirstIsNotProbed)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider;
        AuthenticationOptions options;
        options.tryAnonymousFirst = true;
        f.run(provider, [](RegistryClient &) {}, options);
        EXPECT_TRUE(f.net.http.calls.empty());
    }

    TEST(WithAuthenticatedRegistry, WithoutSavedCredentialsTheProviderIsAskedOnceAndTheyAreSaved)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        f.run(provider, [](RegistryClient &) {});
        EXPECT_EQ(provider.asked, 1);
        EXPECT_EQ(provider.askedFor, std::vector<std::string>{Url});
        const auto saved = AuthManager(f.ta.getPath("auth.json")).loadCredentials(Url);
        EXPECT_EQ(saved.username, "alice");
        EXPECT_EQ(saved.password, "pw");
    }

    // The password changed since it was saved: one more try, with what the provider gives
    TEST(WithAuthenticatedRegistry, RefusedSavedCredentialsAreReplacedByTheProviders)
    {
        AuthFixture f(TEST_NAME);
        f.net.http.on("POST", "/users/authenticate", {problem(401, "Unauthorized"), jsonReply({{"token", "tok-2"}, {"expires", f.net.now + 3600}})});
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "old"));
        ScriptedCredentials provider({AuthCredentials("alice", "new")});
        f.run(provider, [](RegistryClient &) {});
        EXPECT_EQ(provider.asked, 1);
        EXPECT_EQ(f.net.http.callsTo("POST", "/users/authenticate").size(), 2u);
        EXPECT_EQ(AuthManager(f.ta.getPath("auth.json")).loadCredentials(Url).password, "new");
        EXPECT_EQ(f.runs, 1); // the operation ran once: the refusal came before it
    }

    // What the provider gave was wrong too: the user is asked a second time, no more
    TEST(WithAuthenticatedRegistry, ANewLoginIsAttemptedOnceMoreThenTheRefusalLeaves)
    {
        AuthFixture f(TEST_NAME);
        f.net.http.on("POST", "/users/authenticate", problem(401, "Unauthorized", "Invalid credentials"));
        ScriptedCredentials provider({AuthCredentials("alice", "x")});
        try
        {
            f.run(provider, [](RegistryClient &) {});
            FAIL();
        }
        catch (const AuthException &e)
        {
            EXPECT_STREQ(e.what(), "Login failed: Invalid credentials");
        }
        EXPECT_EQ(provider.asked, 2); // nothing saved: asked for the first login and for the second
        EXPECT_EQ(f.runs, 0);
    }

    TEST(WithAuthenticatedRegistry, A401OfTheOperationAsksAgainAndRunsItAgain)
    {
        AuthFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        f.run(provider, [&](RegistryClient &) {
            if (f.runs == 1)
                throw AuthException("Unauthorized");
        });
        EXPECT_EQ(f.runs, 2);
        EXPECT_EQ(provider.asked, 1);
        EXPECT_EQ(f.net.http.callsTo("POST", "/users/authenticate").size(), 2u); // a new login for the new run
    }

    TEST(WithAuthenticatedRegistry, A401TheSecondTimeLeaves)
    {
        AuthFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        EXPECT_THROW(f.run(provider, [](RegistryClient &) { throw AuthException("Unauthorized"); }), AuthException);
        EXPECT_EQ(f.runs, 2);
        EXPECT_EQ(provider.asked, 1);
    }

    // A 403 is an answer, not a missing login; a transport error is not a refusal either
    TEST(WithAuthenticatedRegistry, OtherErrorsNeverAsk)
    {
        AuthFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        EXPECT_THROW(f.run(provider, [](RegistryClient &c) { c.expectOk(problem(403, "Forbidden", "No access")); }),
                     RegistryException);
        EXPECT_THROW(f.run(provider, [](RegistryClient &c) { c.expectOk(transportFailure()); }), RegistryException);
        EXPECT_THROW(f.run(provider, [](RegistryClient &) { throw IndexException("no tag"); }), IndexException);
        EXPECT_EQ(provider.asked, 0);
        EXPECT_EQ(f.runs, 3); // each ran once
    }

    // A refused connection is not a refused password: the user is not asked for another one
    TEST(WithAuthenticatedRegistry, AnUnreachableRegistryIsNotARefusalAndNeverAsksAgain)
    {
        AuthFixture f(TEST_NAME);
        f.net.http.on("POST", "/users/authenticate", transportFailure());
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});

        try
        {
            f.run(provider, [](RegistryClient &) {});
            FAIL() << "the operation ran against an unreachable registry";
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(), "Login failed: could not connect to https://registry.test: Connection refused");
        }
        EXPECT_EQ(provider.asked, 0);
        EXPECT_EQ(f.runs, 0);
        EXPECT_EQ(f.net.http.callsTo("POST", "/users/authenticate").size(), 3u); // one login, tried three times

        // Nothing saved, and the server answered the probe but not the login: the one login needs
        // the credentials once, and a second question is not asked
        AuthFixture g(TEST_NAME + std::string("-unsaved"));
        g.net.http.on("POST", "/users/authenticate", transportFailure(HttpTransportError::Other, "Operation timed out"));
        ScriptedCredentials typed({AuthCredentials("alice", "pw")});
        EXPECT_THROW(g.run(typed, [](RegistryClient &) {}), RegistryException);
        EXPECT_EQ(typed.asked, 1);
    }

    // Only the probe reaches the server: no login, no operation
    TEST(WithAuthenticatedRegistry, AProviderThatCannotAskStopsTheOperationBeforeAnyRequest)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider;
        provider.refuse = true;
        EXPECT_THROW(f.run(provider, [](RegistryClient &) {}), AuthException);
        EXPECT_EQ(provider.asked, 1);
        EXPECT_EQ(f.runs, 0);
        EXPECT_EQ(f.sent(), std::vector<std::string>{"GET /sys/version"});
    }

    TEST(WithAuthenticatedRegistry, EmptyCredentialsFromTheProviderAreNotSent)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider; // answers nothing
        try
        {
            f.run(provider, [](RegistryClient &) {});
            FAIL();
        }
        catch (const AuthException &e)
        {
            EXPECT_STREQ(e.what(), "Cannot authenticate with https://registry.test: no credentials were given");
        }
        EXPECT_EQ(f.sent(), std::vector<std::string>{"GET /sys/version"}); // the probe, no login
    }

    // A public dataset is read without a login; the credentials come when the server says 401
    TEST(WithAuthenticatedRegistry, AnonymousFirstRunsWithoutALogin)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        AuthenticationOptions options;
        options.tryAnonymousFirst = true;
        f.run(provider, [](RegistryClient &c) { EXPECT_TRUE(c.getAuthToken().empty()); }, options);
        EXPECT_EQ(provider.asked, 0);
        EXPECT_TRUE(f.net.http.callsTo("POST", "/users/authenticate").empty());
    }

    TEST(WithAuthenticatedRegistry, AnonymousFirstThen401AsksAndRunsAgainLoggedIn)
    {
        AuthFixture f(TEST_NAME);
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        AuthenticationOptions options;
        options.tryAnonymousFirst = true;
        f.run(provider,
              [&](RegistryClient &c) {
                  if (f.runs == 1)
                      throw AuthException("Unauthorized");
                  EXPECT_EQ(c.getAuthToken(), "tok-1");
              },
              options);
        EXPECT_EQ(f.runs, 2);
        EXPECT_EQ(provider.asked, 1);
    }

    TEST(WithAuthenticatedRegistry, AnonymousFirstStillUsesSavedCredentials)
    {
        AuthFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider;
        AuthenticationOptions options;
        options.tryAnonymousFirst = true;
        f.run(provider, [](RegistryClient &c) { EXPECT_EQ(c.getAuthToken(), "tok-1"); }, options);
        EXPECT_EQ(provider.asked, 0);
    }

    // The answers of a Registry to a push that asks for `needed`; `datasetId` is the id it gives the dataset
    void servePush(fake::Network &net, const std::vector<std::string> &needed, bool existing = true,
                   const std::string &datasetId = "")
    {
        net.http.on("GET", "/orgs/org/ds/ds",
                    existing ? jsonReply(json::array({{{"path", ""}, {"hash", ""}, {"type", 1}, {"size", 0}, {"depth", 0}, {"mtime", 1}}}))
                             : problem(404, "Not Found"));
        json init = {{"neededFiles", needed}, {"neededMeta", json::array()}, {"token", "push-token"}};
        if (!datasetId.empty())
            init["datasetId"] = datasetId;
        net.http.on("POST", "/push/init", jsonReply(init));
        net.http.on("MULTIPART", "/push/upload", reply(200));
        net.http.on("POST", "/push/commit", reply(200));
    }

    // Writes `rel` of the dataset at `root` with the content the user edited it to, and a modified time in the
    // same second as the one of the index: only its sub-second part tells it from the file that was added
    void editSameSecond(const fs::path &root, const std::string &rel, const std::string &content)
    {
        double stored = 0;
        {
            auto db = ddb::open(root.string(), false);
            auto q = db->query("SELECT mtime FROM entries WHERE path = ?");
            q->bind(1, rel);
            ASSERT_TRUE(q->fetch());
            stored = q->getDouble(0);
        }
        writeFile(root / rel, content);
        io::Path(root / rel).setModifiedTimePrecise(stored + (stored - std::floor(stored) < 0.5 ? 0.25 : -0.25));
    }

    // =============================================================== push

    struct PushFixture : RegistryFixture
    {
        IndexFixture ds;

        // `synced`: the dataset was pushed or pulled before (it has the stamp of that sync)
        explicit PushFixture(const std::string &name, bool tagged = true, bool synced = true)
            : RegistryFixture(name), ds(name + "-ds", "ds", true)
        {
            writeFile(ds.root / "a.txt", "alpha");
            writeFile(ds.root / "sub" / "b.txt", "beta beta");
            addToIndex(ds.db.get(), {(ds.root / "a.txt").string(), (ds.root / "sub").string()});
            if (tagged)
                TagManager(ds.db.get()).setTag(Tag);
            // A stamp that is not the dataset's: what the last push left
            if (synced)
                SyncManager(ds.db.get()).setLastStamp(Dataset, json{{"checksum", "last-push"}, {"entries", json::array()}});
            ds.db->close();
        }

        void serve(const std::vector<std::string> &needed, bool existing = true, const std::string &datasetId = "")
        {
            servePush(net, needed, existing, datasetId);
        }

        void recordSync(const TagComponents &target, const json &stamp)
        {
            auto db = ddb::open(ds.root.string(), false);
            SyncManager(db.get()).setLastStamp(target, stamp);
        }

        std::string lastChecksum()
        {
            auto db = ddb::open(ds.root.string(), false);
            return SyncManager(db.get()).getLastStamp(Dataset)["checksum"];
        }
        std::string datasetChecksum()
        {
            auto db = ddb::open(ds.root.string(), false);
            return db->getStampChecksum();
        }
    };

    TEST(Push, SendsInitTheNeededFilesAndTheCommitInOrder)
    {
        PushFixture f(TEST_NAME);
        f.serve({"a.txt", "sub/b.txt"});
        auto client = f.loggedIn();
        std::ostringstream out;

        pushDataset(client, f.ds.root.string(), out);

        EXPECT_TRUE(f.net.http.unexpected.empty());
        std::vector<std::string> sequence;
        for (const auto &c : f.net.http.calls)
            sequence.push_back(c.method + " " + c.path.substr(std::string(Url).size()));
        EXPECT_EQ(sequence, (std::vector<std::string>{"GET /orgs/org/ds/ds", "POST /orgs/org/ds/ds/push/init",
                                                      "MULTIPART /orgs/org/ds/ds/push/upload",
                                                      "MULTIPART /orgs/org/ds/ds/push/upload",
                                                      "POST /orgs/org/ds/ds/push/commit"}));

        const auto init = f.net.http.callsTo("POST", "/push/init").at(0);
        EXPECT_EQ(init.header("Authorization"), "Bearer tok-1");
        EXPECT_EQ(init.field("checksum"), "last-push");
        EXPECT_EQ(json::parse(init.field("stamp"))["checksum"], f.datasetChecksum());

        const auto uploads = f.net.http.callsTo("MULTIPART", "/push/upload");
        EXPECT_EQ(uploads.at(0).part("path"), "a.txt");
        EXPECT_EQ(uploads.at(0).part("file"), "alpha");
        EXPECT_EQ(uploads.at(0).part("token"), "push-token");
        EXPECT_EQ(uploads.at(1).part("path"), "sub/b.txt");
        EXPECT_EQ(uploads.at(1).part("file"), "beta beta");
        EXPECT_EQ(uploads.at(0).header("Authorization"), "Bearer tok-1");

        EXPECT_EQ(f.net.http.callsTo("POST", "/push/commit").at(0).field("token"), "push-token");

        EXPECT_EQ(out.str(), "Pushing to 'https://registry.test/org/ds'\nTransferring 'a.txt'\nTransferring 'sub/b.txt'\nPush completed\n");
        EXPECT_EQ(f.lastChecksum(), f.datasetChecksum()); // the push is recorded
    }

    TEST(Push, ANewDatasetIsPushedAsNew)
    {
        PushFixture f(TEST_NAME);
        f.serve({"a.txt"}, false);
        auto client = f.loggedIn();
        std::ostringstream out;
        pushDataset(client, f.ds.root.string(), out);
        EXPECT_NE(out.str().find("Pushing to new 'https://registry.test/org/ds'"), std::string::npos) << out.str();
        EXPECT_EQ(f.net.http.callsTo("MULTIPART", "/push/upload").size(), 1u);
    }

    // The id the Registry gives the dataset is what the sync is recorded with, and a Registry that
    // gives none leaves none
    TEST(Push, TheIdOfTheDatasetIsRecordedWithTheSync)
    {
        PushFixture f(TEST_NAME);
        auto client = f.loggedIn();
        std::ostringstream out;
        const auto recordedId = [&f]
        {
            auto db = ddb::open(f.ds.root.string(), false);
            return datasetIdOf(SyncManager(db.get()).getLastStamp(Dataset));
        };

        f.serve({"a.txt", "sub/b.txt"}, true, "id-1");
        pushDataset(client, f.ds.root.string(), out);
        EXPECT_EQ(recordedId(), "id-1");
        EXPECT_EQ(f.lastChecksum(), f.datasetChecksum());

        f.serve({}, true, "id-2");
        pushDataset(client, f.ds.root.string(), out);
        EXPECT_EQ(recordedId(), "id-2");

        f.serve({});
        pushDataset(client, f.ds.root.string(), out);
        EXPECT_EQ(recordedId(), "");
    }

    TEST(Push, NothingNeededIsJustInitAndCommit)
    {
        PushFixture f(TEST_NAME);
        f.serve({});
        auto client = f.loggedIn();
        std::ostringstream out;
        pushDataset(client, f.ds.root.string(), out);
        EXPECT_TRUE(f.net.http.callsTo("MULTIPART", "/push/upload").empty());
        EXPECT_EQ(f.net.http.callsTo("POST", "/push/commit").size(), 1u);
    }

    // The push that dies half way: the second upload fails. Nothing is committed, nothing is sent
    // twice, and the dataset does not record a push that did not happen.
    TEST(Push, AFailureHalfWayCommitsNothingAndIsNotTriedAgain)
    {
        PushFixture f(TEST_NAME);
        f.serve({"a.txt", "sub/b.txt"});
        f.net.http.on("MULTIPART", "/push/upload", {reply(200), problem(500, "Internal Server Error", "disk full")});
        auto client = f.loggedIn();
        std::ostringstream out;

        try
        {
            pushDataset(client, f.ds.root.string(), out);
            FAIL();
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(), "Error response from registry: disk full");
        }

        EXPECT_EQ(f.net.http.callsTo("MULTIPART", "/push/upload").size(), 2u); // one attempt per file
        EXPECT_TRUE(f.net.http.callsTo("POST", "/push/commit").empty());
        EXPECT_TRUE(f.net.sleeps.empty());
        EXPECT_EQ(f.lastChecksum(), "last-push");
        EXPECT_EQ(out.str().find("Push completed"), std::string::npos);
    }

    TEST(Push, ALostConnectionDuringAnUploadIsReportedAndNotTriedAgain)
    {
        PushFixture f(TEST_NAME);
        f.serve({"a.txt", "sub/b.txt"});
        f.net.http.on("MULTIPART", "/push/upload",
                      {reply(200), transportFailure(HttpTransportError::Other, "Connection reset by peer")});
        auto client = f.loggedIn();
        std::ostringstream out;
        try
        {
            pushDataset(client, f.ds.root.string(), out);
            FAIL();
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(),
                         "Registry request failed: request to https://registry.test failed: Connection reset by peer");
        }
        EXPECT_EQ(f.net.http.callsTo("MULTIPART", "/push/upload").size(), 2u);
        EXPECT_TRUE(f.net.http.callsTo("POST", "/push/commit").empty());
    }

    TEST(Push, TheRegistryHasChangesThatMustBePulledFirst)
    {
        PushFixture f(TEST_NAME);
        f.serve({});
        f.net.http.on("POST", "/push/init", jsonReply({{"pullRequired", true}}));
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pushDataset(client, f.ds.root.string(), out), PullRequiredException);
        EXPECT_TRUE(f.net.http.callsTo("MULTIPART", "/push/upload").empty());
    }

    TEST(Push, A403IsAnErrorOfTheUserNotOfTheLogin)
    {
        PushFixture f(TEST_NAME);
        f.serve({});
        f.net.http.on("POST", "/push/init", problem(403, "Forbidden", "You cannot push to this dataset"));
        auto client = f.loggedIn();
        std::ostringstream out;
        try
        {
            pushDataset(client, f.ds.root.string(), out);
            FAIL();
        }
        catch (const AuthException &)
        {
            FAIL() << "a 403 is not an AuthException";
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(), "Error response from registry: You cannot push to this dataset");
        }
    }

    TEST(Push, A401IsAnAuthError)
    {
        PushFixture f(TEST_NAME);
        f.serve({});
        f.net.http.on("POST", "/push/init", problem(401, "Unauthorized"));
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pushDataset(client, f.ds.root.string(), out), AuthException);
    }

    TEST(Push, AnAnswerWithoutTheNeededFilesIsInvalid)
    {
        PushFixture f(TEST_NAME);
        f.serve({});
        f.net.http.on("POST", "/push/init", reply(200, R"({"token":"t"})"));
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pushDataset(client, f.ds.root.string(), out), RegistryException);
    }

    // Nothing was ever synced: the Registry is told the dataset it last saw was empty, not that
    // it has the dataset's own checksum (which is true of no Registry)
    TEST(Push, TheFirstPushNamesTheEmptyDatasetAsTheStampOfTheRegistry)
    {
        PushFixture f(TEST_NAME, true, false);
        f.serve({"a.txt", "sub/b.txt"});
        auto client = f.loggedIn();
        std::ostringstream out;

        pushDataset(client, f.ds.root.string(), out);

        const auto init = f.net.http.callsTo("POST", "/push/init").at(0);
        EXPECT_EQ(init.field("checksum"), Database::emptyStamp()["checksum"].get<std::string>());
        EXPECT_NE(init.field("checksum"), f.datasetChecksum());
        EXPECT_EQ(json::parse(init.field("stamp"))["checksum"], f.datasetChecksum()); // what is pushed is the dataset

        // and it is the dataset that was pushed which the next push is based on
        EXPECT_EQ(f.lastChecksum(), f.datasetChecksum());
    }

    // A pull is required, with its own message, when the Registry has content of its own
    TEST(Push, AFirstPushToADatasetWithContentIsToldToPullFirst)
    {
        PushFixture f(TEST_NAME, true, false);
        f.serve({});
        f.net.http.on("POST", "/push/init", jsonReply({{"pullRequired", true}}));
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pushDataset(client, f.ds.root.string(), out), PullRequiredException);
        EXPECT_TRUE(f.net.http.callsTo("MULTIPART", "/push/upload").empty());
    }

    // The tag moved to another dataset of the Registry: the stamp of the first says nothing about it
    TEST(Push, TheFirstPushAfterTheTagMovedNamesTheEmptyDataset)
    {
        PushFixture f(TEST_NAME, true, false);
        f.recordSync(OtherDataset, {{"checksum", "of-the-other"}});
        f.serve({});
        auto client = f.loggedIn();
        std::ostringstream out;

        pushDataset(client, f.ds.root.string(), out);

        EXPECT_EQ(f.net.http.callsTo("POST", "/push/init").at(0).field("checksum"),
                  Database::emptyStamp()["checksum"].get<std::string>());
        auto db = ddb::open(f.ds.root.string(), false);
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(OtherDataset)["checksum"], "of-the-other"); // left as it was
    }

    // The Registry checks the checksum, so one recorded for the Registry alone is safe to send
    TEST(Push, AStampOfAnOlderVersionIsSentToTheRegistryThatChecksIt)
    {
        PushFixture f(TEST_NAME, true, false);
        writeFile(f.ds.root / ".ddb" / SYNCFILE, json{{Url, {{"checksum", "older"}}}}.dump());
        f.serve({});
        auto client = f.loggedIn();
        std::ostringstream out;

        pushDataset(client, f.ds.root.string(), out);

        EXPECT_EQ(f.net.http.callsTo("POST", "/push/init").at(0).field("checksum"), "older");
        EXPECT_EQ(f.lastChecksum(), f.datasetChecksum()); // recorded for the dataset
    }

    // Older versions recorded a push to another Registry (--remote) for the Registry of the tag
    TEST(Push, AStampOfAnOlderVersionIsSentToAnotherRegistryThanTheTag)
    {
        PushFixture f(TEST_NAME, true, false);
        const TagComponents tagged{"https://elsewhere.test", "org", "ds"};
        {
            auto db = ddb::open(f.ds.root.string(), false);
            TagManager(db.get()).setTag(tagged.fullTag());
        }
        writeFile(f.ds.root / ".ddb" / SYNCFILE, json{{tagged.registryUrl, {{"checksum", "older"}}}}.dump());
        f.serve({});
        auto client = f.loggedIn(); // a client of `Url`
        std::ostringstream out;

        pushDataset(client, f.ds.root.string(), out);

        EXPECT_EQ(f.net.http.callsTo("POST", "/push/init").at(0).field("checksum"), "older");
        EXPECT_EQ(f.lastChecksum(), f.datasetChecksum()); // recorded for the Registry that answered
    }

    TEST(Push, ADatasetWithoutATagCannotBePushed)
    {
        PushFixture f(TEST_NAME, false);
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pushDataset(client, f.ds.root.string(), out), IndexException);
        EXPECT_TRUE(f.net.http.calls.empty());
    }

    TEST(PushManager, TheMetaRequestIsAFormWithTheToken)
    {
        RegistryFixture f(TEST_NAME);
        f.net.http.on("POST", "/orgs/o/ds/d/push/meta", reply(200));
        auto client = f.loggedIn();
        PushManager pm(&client, "o", "d");
        pm.meta(json::array({{{"id", "1"}}}), "push-token");
        const auto &call = f.net.http.calls.at(0);
        EXPECT_EQ(call.header("Authorization"), "Bearer tok-1");
        EXPECT_EQ(call.field("token"), "push-token");
        EXPECT_EQ(json::parse(call.field("meta")).size(), 1u);
    }

    // =============================================================== pull / clone

    struct PullFixture : RegistryFixture
    {
        IndexFixture remote;
        IndexFixture local;
        json remoteStamp;

        // `synced`: the local dataset was pulled before, and has not changed since
        explicit PullFixture(const std::string &name, const std::map<std::string, std::string> &remoteFiles,
                             const std::map<std::string, std::string> &localFiles = {}, bool tagged = true,
                             bool synced = true)
            : RegistryFixture(name), remote(name, "remote", true), local(name, "local", false)
        {
            std::vector<std::string> paths;
            for (const auto &[p, content] : remoteFiles)
            {
                writeFile(remote.root / p, content);
                paths.push_back((remote.root / p).string());
            }
            if (!paths.empty())
                addToIndex(remote.db.get(), paths);
            remoteStamp = remote.db->getStamp();

            paths.clear();
            for (const auto &[p, content] : localFiles)
            {
                writeFile(local.root / p, content);
                paths.push_back((local.root / p).string());
            }
            if (!paths.empty())
                addToIndex(local.db.get(), paths);
            if (tagged)
                TagManager(local.db.get()).setTag(Tag);
            // The stamp of the last pull: the dataset as it is
            if (synced)
                SyncManager(local.db.get()).setLastStamp(Dataset, local.db->getStamp());
            local.db->close();

            net.http.on("GET", "/orgs/org/ds/ds/stamp", jsonReply(remoteStamp));
        }

        // The stamp of the local dataset as it is, recorded as the last sync with `target`
        void recordSync(const TagComponents &target)
        {
            auto db = ddb::open(local.root.string(), false);
            SyncManager(db.get()).setLastStamp(target, db->getStamp());
        }

        // The same as an older version recorded it: for the Registry, whatever the dataset
        void recordSyncOfOlderVersion()
        {
            auto db = ddb::open(local.root.string(), false);
            writeFile(local.root / ".ddb" / SYNCFILE, json{{Url, db->getStamp()}}.dump());
        }

        bool isIndexed(const std::string &path)
        {
            auto db = ddb::open(local.root.string(), false);
            return getEntry(db.get(), path).has_value();
        }
    };

    TEST(Pull, DownloadsOneNewFileWithAGetAndAppliesIt)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "remote one"}});
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=r1.txt", reply(200, "remote one"));
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_TRUE(f.net.http.unexpected.empty());
        EXPECT_EQ(slurp(f.local.root / "r1.txt"), "remote one");
        EXPECT_EQ(f.net.http.callsTo("DOWNLOAD", "path=r1.txt").at(0).header("Cookie"), "jwtToken=tok-1");
        EXPECT_NE(out.str().find("Pulling from 'https://registry.test/org/ds'"), std::string::npos) << out.str();
        EXPECT_NE(out.str().find("A\tr1.txt"), std::string::npos) << out.str();
        EXPECT_NE(out.str().find("Pull completed"), std::string::npos) << out.str();

        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_TRUE(getEntry(db.get(), "r1.txt").has_value()); // indexed
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
        EXPECT_TRUE(fs::is_empty(db->ddbDirectory() / "tmp" / "pull_cache") || !fs::exists(db->ddbDirectory() / "tmp" / "pull_cache" / "org-ds"));
    }

    // The first pull has no stamp of a previous one: the baseline is the empty dataset, not the
    // local one. With the local one, a file the Registry does not have was a file the Registry
    // deleted, and the first pull deleted it from the disk.
    TEST(Pull, TheFirstPullKeepsTheLocalFilesTheRegistryDoesNotHave)
    {
        PullFixture f(TEST_NAME, {}, {{"mine.txt", "mine"}}, true, false);
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
        EXPECT_EQ(out.str().find("D\tmine.txt"), std::string::npos) << out.str();
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_TRUE(getEntry(db.get(), "mine.txt").has_value());
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
    }

    TEST(Pull, TheFirstPullAddsTheRemoteFilesAndKeepsTheLocalOnes)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "remote one"}}, {{"mine.txt", "mine"}}, true, false);
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=r1.txt", reply(200, "remote one"));
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "r1.txt"), "remote one");
        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
    }

    // The tag was moved to another dataset of the same Registry (ddb tag). The files that were synced
    // with the first are not files the second deleted.
    TEST(Pull, TheFirstPullAfterTheTagMovedDeletesNothing)
    {
        PullFixture f(TEST_NAME, {}, {{"mine.txt", "mine"}, {"sub/too.txt", "too"}}, true, false);
        f.recordSync(OtherDataset);
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
        EXPECT_EQ(slurp(f.local.root / "sub" / "too.txt"), "too");
        EXPECT_TRUE(f.isIndexed("mine.txt"));
        EXPECT_EQ(out.str().find("D\t"), std::string::npos) << out.str();
        EXPECT_EQ(out.str().find("Note:"), std::string::npos) << out.str();
    }

    // Moved and moved back: each dataset has kept its own baseline, so a file the Registry deleted
    // since the sync with it is still deleted here
    TEST(Pull, TheTagMovedBackFindsTheStampOfItsOwnLastSync)
    {
        PullFixture f(TEST_NAME, {}, {{"gone.txt", "gone"}}); // synced with the dataset
        {
            auto db = ddb::open(f.local.root.string(), false);
            SyncManager(db.get()).setLastStamp(OtherDataset, Database::emptyStamp());
        }
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_FALSE(fs::exists(f.local.root / "gone.txt"));
        EXPECT_FALSE(f.isIndexed("gone.txt"));
    }

    // --remote names another Registry than the tag: the stamp is the one of the Registry that
    // answers, not the one of the tag
    TEST(Pull, APullFromAnotherRegistryThanTheTagDeletesNothing)
    {
        PullFixture f(TEST_NAME, {}, {{"mine.txt", "mine"}}, true, false);
        const TagComponents tagged{"https://elsewhere.test", "org", "ds"};
        {
            auto db = ddb::open(f.local.root.string(), false);
            TagManager(db.get()).setTag(tagged.fullTag());
        }
        f.recordSync(tagged);
        auto client = f.loggedIn(); // a client of `Url`
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
        EXPECT_NE(SyncManager(db.get()).getLastStamp(tagged)["checksum"], f.remoteStamp["checksum"]);
    }

    // Nothing says which dataset the stamp of an older version belongs to, and the Registry is not
    // at it: no file is deleted on its word
    TEST(Pull, AStampOfAnOlderVersionTheRegistryIsNotAtDeletesNothing)
    {
        PullFixture f(TEST_NAME, {}, {{"mine.txt", "mine"}}, true, false);
        f.recordSyncOfOlderVersion();
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
        EXPECT_TRUE(f.isIndexed("mine.txt"));
        EXPECT_NE(out.str().find("Note: the last sync was recorded by an older version"), std::string::npos) << out.str();

        // and it is recorded for the dataset: the next pull has its own baseline
        std::ostringstream again;
        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, again);
        EXPECT_EQ(again.str().find("Note:"), std::string::npos) << again.str();
        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
    }

    // The Registry is still at the stamp of an older version: it is the baseline, and a file deleted
    // here since is not downloaded again
    TEST(Pull, AStampOfAnOlderVersionTheRegistryIsAtIsTheBaseline)
    {
        PullFixture f(TEST_NAME, {{"a.txt", "a"}, {"b.txt", "b"}}, {{"a.txt", "a"}, {"b.txt", "b"}}, true, false);
        f.recordSyncOfOlderVersion();
        {
            auto db = ddb::open(f.local.root.string(), false);
            removeFromIndex(db.get(), {(f.local.root / "b.txt").string()});
        }
        fs::remove(f.local.root / "b.txt");
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_FALSE(fs::exists(f.local.root / "b.txt"));
        EXPECT_TRUE(fs::exists(f.local.root / "a.txt"));
        EXPECT_NE(out.str().find("Everything up-to-date"), std::string::npos) << out.str();
        EXPECT_EQ(out.str().find("Note:"), std::string::npos) << out.str();
    }

    // The same, recorded by an older version that was told another Registry than the tag (--remote)
    TEST(Pull, AStampOfAnOlderVersionIsMentionedWhenAnotherRegistryThanTheTagAnswers)
    {
        PullFixture f(TEST_NAME, {}, {{"mine.txt", "mine"}}, true, false);
        const TagComponents tagged{"https://elsewhere.test", "org", "ds"};
        {
            auto db = ddb::open(f.local.root.string(), false);
            TagManager(db.get()).setTag(tagged.fullTag());
            writeFile(f.local.root / ".ddb" / SYNCFILE, json{{tagged.registryUrl, db->getStamp()}}.dump());
        }
        auto client = f.loggedIn(); // a client of `Url`
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "mine.txt"), "mine");
        EXPECT_NE(out.str().find("Note: the last sync was recorded by an older version"), std::string::npos) << out.str();
    }

    // A first pull of a dataset that has files in common with the Registry: after an older version
    // recorded the last sync, or after the tag moved. The Registry has a new file, so the stamp of
    // an older version proves nothing.
    struct FirstPull : testing::TestWithParam<bool>
    {
        static constexpr const char *New = "new.txt";

        // A parameterized name has a "/", which is no folder name
        static std::string areaName()
        {
            auto name = TEST_NAME;
            std::replace(name.begin(), name.end(), '/', '-');
            return name;
        }

        PullFixture f{areaName(), {{"a.txt", "alpha"}, {"b.txt", "bravo"}, {New, "new"}},
                      {{"a.txt", "alpha"}, {"b.txt", "bravo"}}, true, false};
        std::ostringstream out;

        void SetUp() override
        {
            if (GetParam())
                f.recordSyncOfOlderVersion();
            else
                f.recordSync(OtherDataset);
            f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=new.txt", reply(200, "new"));
        }

        void pull(MergeStrategy strategy = MergeStrategy::DontMerge)
        {
            auto client = f.loggedIn();
            pullDataset(client, f.local.root.string(), strategy, out);
            EXPECT_TRUE(f.net.http.unexpected.empty()); // only the new file is downloaded
            EXPECT_EQ(slurp(f.local.root / New), "new");
        }
    };

    TEST_P(FirstPull, AFileEditedSinceItWasIndexedKeepsTheEdit)
    {
        for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs, MergeStrategy::KeepTheirs})
        {
            SCOPED_TRACE(static_cast<int>(strategy));
            writeFile(f.local.root / "a.txt", "an edit that was not added yet");
            pull(strategy);
            EXPECT_EQ(slurp(f.local.root / "a.txt"), "an edit that was not added yet");

            // The next strategy is a first pull again
            fs::remove(f.local.root / ".ddb" / SYNCFILE);
            fs::remove(f.local.root / New);
            auto db = ddb::open(f.local.root.string(), false);
            removeFromIndex(db.get(), {(f.local.root / New).string()});
        }
    }

    TEST_P(FirstPull, AFileDeletedFromTheDiskOnlyIsNotAnError)
    {
        fs::remove(f.local.root / "a.txt");
        pull();
        EXPECT_FALSE(fs::exists(f.local.root / "a.txt")); // as with the pulls that follow
        EXPECT_TRUE(f.isIndexed("a.txt"));
        EXPECT_NE(out.str().find("Pull completed"), std::string::npos) << out.str();
    }

    // Neither copied nor written again: the file on the disk is the same file
    TEST_P(FirstPull, AFileBothSidesHaveIsNotTouched)
    {
        const auto link = f.local.ta.getPath("link-to-a.txt");
        fs::create_hard_link(f.local.root / "a.txt", link);
        pull();
        EXPECT_TRUE(fs::equivalent(f.local.root / "a.txt", link));
        EXPECT_NE(out.str().find("Delta: files (+1,-0)"), std::string::npos) << out.str();
    }

    // Removed from the index (ddb rm leaves the file on the disk) and edited
    TEST_P(FirstPull, AFileThatIsNotInTheIndexIsAConflict)
    {
        {
            auto db = ddb::open(f.local.root.string(), false);
            removeFromIndex(db.get(), {(f.local.root / "a.txt").string()});
        }
        writeFile(f.local.root / "a.txt", "mine");
        const auto staging = f.remote.ta.getFolder("staging");
        writeFile(staging / "a.txt", "alpha");
        writeFile(staging / New, "new");
        const auto zipFile = f.remote.ta.getPath("remote.zip");
        zipFolder(io::toUtf8(staging), io::toUtf8(zipFile));
        f.net.http.on("DOWNLOAD-POST", "/orgs/org/ds/ds/download", reply(200, slurp(zipFile)));

        EXPECT_THROW(pull(), ConflictException);
        EXPECT_EQ(slurp(f.local.root / "a.txt"), "mine");
        EXPECT_NE(out.str().find("C\ta.txt (on the remote, and what is here is not in the index)"),
                  std::string::npos)
            << out.str();

        // Settled: the file is ours, in the index as well
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=a.txt", reply(200, "alpha"));
        pull(MergeStrategy::KeepOurs);
        EXPECT_EQ(slurp(f.local.root / "a.txt"), "mine");
        EXPECT_TRUE(f.isIndexed("a.txt"));
    }

    INSTANTIATE_TEST_SUITE_P(, FirstPull, testing::Bool(), [](const auto &i)
                             { return i.param ? "StampOfAnOlderVersion" : "TagMoved"; });

    // Not a first pull: the Registry has a new file where the user has one that was not added yet
    TEST(Pull, AnUntrackedFileWhereTheRegistryHasANewOneIsAConflict)
    {
        PullFixture f(TEST_NAME, {{"a.txt", "alpha"}, {"b.txt", "theirs"}}, {{"a.txt", "alpha"}});
        writeFile(f.local.root / "b.txt", "mine");
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=b.txt", reply(200, "theirs"));
        auto client = f.loggedIn();
        std::ostringstream out;

        EXPECT_THROW(pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out), ConflictException);
        EXPECT_EQ(slurp(f.local.root / "b.txt"), "mine");
        EXPECT_FALSE(f.isIndexed("b.txt"));

        pullDataset(client, f.local.root.string(), MergeStrategy::KeepTheirs, out);
        EXPECT_EQ(slurp(f.local.root / "b.txt"), "theirs");
        EXPECT_TRUE(f.isIndexed("b.txt"));
    }

    // The Registry deleted the folder, where the user edited a file and has one that was not added
    TEST(Pull, AFolderTheRegistryDeletedStaysWithTheFilesOfTheUser)
    {
        for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs})
        {
            SCOPED_TRACE(strategy);
            PullFixture f(TEST_NAME + std::to_string(strategy), {}, {{"dir/mine.txt", "mine"}, {"dir/gone.txt", "gone"}});
            {
                auto db = ddb::open(f.local.root.string(), false);
                addToIndex(db.get(), {(f.local.root / "dir").string()});
                SyncManager(db.get()).setLastStamp(Dataset, db->getStamp());
                writeFile(f.local.root / "dir" / "mine.txt", "edited");
                addToIndex(db.get(), {(f.local.root / "dir" / "mine.txt").string()});
            }
            writeFile(f.local.root / "dir" / "untracked.txt", "untracked");
            auto client = f.loggedIn();
            std::ostringstream out;

            if (strategy == MergeStrategy::DontMerge)
                EXPECT_THROW(pullDataset(client, f.local.root.string(), strategy, out), ConflictException);
            else
                pullDataset(client, f.local.root.string(), strategy, out);

            EXPECT_EQ(slurp(f.local.root / "dir" / "mine.txt"), "edited");
            EXPECT_EQ(slurp(f.local.root / "dir" / "untracked.txt"), "untracked");
            EXPECT_FALSE(fs::exists(f.local.root / "dir" / "gone.txt"));
            EXPECT_TRUE(f.isIndexed("dir"));
            EXPECT_TRUE(f.isIndexed("dir/mine.txt"));
            EXPECT_FALSE(f.isIndexed("dir/gone.txt"));
        }
    }

    // Deleted from the disk without ddb rm, and the Registry has the content at another path
    TEST(Pull, TheContentOfAFileDeletedFromTheDiskIsDownloaded)
    {
        PullFixture f(TEST_NAME, {{"a.txt", "alpha"}, {"copy.txt", "alpha"}}, {{"a.txt", "alpha"}});
        fs::remove(f.local.root / "a.txt");
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=copy.txt", reply(200, "alpha"));
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "copy.txt"), "alpha");
    }

    // Both sides have the path and the content differs: nobody deleted or changed it since a
    // sync (there was none), so it is a conflict for the user to settle, not an overwrite
    TEST(Pull, TheFirstPullReportsAFileBothSidesHaveAsAConflict)
    {
        PullFixture f(TEST_NAME, {{"both.txt", "theirs"}}, {{"both.txt", "ours"}}, true, false);
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=both.txt", reply(200, "theirs"));
        auto client = f.loggedIn();
        std::ostringstream out;

        // Stopped, not completed: an error (exit code 1 in the CLI)
        try
        {
            pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);
            FAIL() << "a pull with conflicts completed";
        }
        catch (const ConflictException &e)
        {
            EXPECT_STREQ(e.what(), "Pull stopped: 1 conflict. Use --keep-theirs or --keep-ours.");
        }

        EXPECT_EQ(slurp(f.local.root / "both.txt"), "ours");
        EXPECT_NE(out.str().find("C\tboth.txt"), std::string::npos) << out.str();
        EXPECT_EQ(out.str().find("Pull completed"), std::string::npos) << out.str();
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_NE(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]); // not recorded: conflicts
        EXPECT_FALSE(fs::exists(db->ddbDirectory() / "tmp" / "pull_cache" / "org-ds")); // cleaned up all the same
    }

    // The conflicts settled: --keep-ours completes the pull and records it
    TEST(Pull, KeepOursCompletesAPullWithConflicts)
    {
        PullFixture f(TEST_NAME, {{"both.txt", "theirs"}}, {{"both.txt", "ours"}}, true, false);
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=both.txt", reply(200, "theirs"));
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::KeepOurs, out);

        EXPECT_EQ(slurp(f.local.root / "both.txt"), "ours");
        EXPECT_NE(out.str().find("Pull completed"), std::string::npos) << out.str();
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
    }

    // =============================================================== pull: files edited and not added

    // The Registry changed (or deleted) a.txt, and the user edited it and did not add it
    struct EditedFilePull : PullFixture
    {
        static constexpr const char *Edit = "an edit that was not added";

        explicit EditedFilePull(const std::string &name, const std::map<std::string, std::string> &remoteFiles,
                                const std::map<std::string, std::string> &localFiles = {{"a.txt", "alpha"}})
            : PullFixture(name, remoteFiles, localFiles)
        {
            net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=a.txt", reply(200, "theirs"));
        }

        void edit(const std::string &rel = "a.txt") { editSameSecond(local.root, rel, Edit); }
        std::string file(const std::string &rel = "a.txt") const { return slurp(local.root / rel); }

        std::string pull(MergeStrategy strategy)
        {
            auto client = loggedIn();
            std::ostringstream out;
            try
            {
                pullDataset(client, local.root.string(), strategy, out);
            }
            catch (const ConflictException &)
            {
                conflictsStopped = true;
            }
            return out.str();
        }

        bool recorded()
        {
            auto db = ddb::open(local.root.string(), false);
            return SyncManager(db.get()).getLastStamp(Dataset)["checksum"] == remoteStamp["checksum"];
        }

        std::string indexedHash(const std::string &rel = "a.txt")
        {
            auto db = ddb::open(local.root.string(), false);
            return hashOf(db.get(), rel);
        }

        std::string diskHash(const std::string &rel = "a.txt") const { return Hash::fileSHA256((local.root / rel).string()); }

        // The push that follows: the stamp it sends, and what it uploads
        json push(const std::vector<std::string> &needed, std::ostream &out)
        {
            servePush(net, needed);
            auto client = loggedIn();
            pushDataset(client, local.root.string(), out);
            return json::parse(net.http.callsTo("POST", "/push/init").back().field("stamp"));
        }

        bool conflictsStopped = false;
    };

    bool hasEntry(const json &stamp, const std::string &path, const std::string &hash)
    {
        for (const auto &entry : stamp["entries"])
            if (entry.contains(path))
                return hash.empty() || entry[path] == hash;
        return false;
    }

    TEST(Pull, AnEditedFileTheRegistryChangedIsAConflict)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        f.edit();

        const auto out = f.pull(MergeStrategy::DontMerge);

        EXPECT_TRUE(f.conflictsStopped);
        EXPECT_EQ(f.file(), EditedFilePull::Edit);
        EXPECT_NE(out.find("C\ta.txt (changed on the remote, and edited here and not added)\n"), std::string::npos) << out;
        EXPECT_FALSE(f.recorded());
    }

    // The edit goes in the index, and the push sends it: the Registry has no reason to refuse it, or to
    // be given the old content again
    TEST(Pull, KeepOursKeepsTheEditAndThePushSendsIt)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        f.edit();

        const auto pulled = f.pull(MergeStrategy::KeepOurs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_NE(pulled.find("Pull completed"), std::string::npos) << pulled;
        EXPECT_EQ(f.file(), EditedFilePull::Edit);
        EXPECT_EQ(f.indexedHash(), f.diskHash());
        EXPECT_TRUE(f.recorded());

        std::ostringstream out;
        const auto stamp = f.push({"a.txt"}, out);
        EXPECT_TRUE(hasEntry(stamp, "a.txt", f.diskHash()));
        const auto uploads = f.net.http.callsTo("MULTIPART", "/push/upload");
        ASSERT_EQ(uploads.size(), 1u);
        EXPECT_EQ(uploads[0].part("file"), EditedFilePull::Edit);

        // The push is recorded: the next one is based on what the dataset is now
        f.push({}, out);
        const auto inits = f.net.http.callsTo("POST", "/push/init"); // of the second client
        ASSERT_EQ(inits.size(), 1u);
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_EQ(inits[0].field("checksum"), db->getStampChecksum());
        EXPECT_EQ(json::parse(inits[0].field("stamp"))["checksum"], db->getStampChecksum());
    }

    TEST(Pull, KeepTheirsReplacesTheEditedFile)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        f.edit();

        f.pull(MergeStrategy::KeepTheirs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(f.file(), "theirs");
        EXPECT_EQ(f.indexedHash(), f.diskHash());
        EXPECT_TRUE(f.recorded());
    }

    // Both have the content: nothing to settle, and the index has it
    TEST(Pull, AFileEditedToTheContentOfTheRegistryIsNoConflict)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        editSameSecond(f.local.root, "a.txt", "theirs");

        const auto out = f.pull(MergeStrategy::DontMerge);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(out.find("C\t"), std::string::npos) << out;
        EXPECT_EQ(f.file(), "theirs");
        EXPECT_EQ(f.indexedHash(), f.diskHash());
        EXPECT_TRUE(f.recorded());
    }

    TEST(Pull, AnEditedFileTheRegistryDeletedIsAConflict)
    {
        EditedFilePull f(TEST_NAME, {});
        f.edit();

        const auto out = f.pull(MergeStrategy::DontMerge);

        EXPECT_TRUE(f.conflictsStopped);
        EXPECT_EQ(f.file(), EditedFilePull::Edit);
        EXPECT_NE(out.find("C\ta.txt (deleted on the remote, and edited here and not added)\n"), std::string::npos) << out;
        EXPECT_FALSE(f.recorded());
        EXPECT_NE(f.indexedHash(), "<missing>");
    }

    TEST(Pull, KeepOursKeepsAnEditedFileTheRegistryDeletedAndThePushSendsIt)
    {
        EditedFilePull f(TEST_NAME, {});
        f.edit();

        f.pull(MergeStrategy::KeepOurs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(f.file(), EditedFilePull::Edit);
        EXPECT_EQ(f.indexedHash(), f.diskHash());
        std::ostringstream out;
        EXPECT_TRUE(hasEntry(f.push({"a.txt"}, out), "a.txt", f.diskHash()));
    }

    TEST(Pull, KeepTheirsDeletesAnEditedFileTheRegistryDeleted)
    {
        EditedFilePull f(TEST_NAME, {});
        f.edit();

        f.pull(MergeStrategy::KeepTheirs);

        EXPECT_FALSE(fs::exists(f.local.root / "a.txt"));
        EXPECT_EQ(f.indexedHash(), "<missing>");
    }

    // The folder of the file stays with it; what the Registry deleted next to it goes
    TEST(Pull, AnEditedFileInAFolderTheRegistryDeletedStaysWithItsFolder)
    {
        for (const auto strategy : {MergeStrategy::DontMerge, MergeStrategy::KeepOurs})
        {
            SCOPED_TRACE(strategy);
            EditedFilePull f(TEST_NAME + std::to_string(strategy), {}, {{"dir/a.txt", "alpha"}, {"dir/b.txt", "bravo"}});
            {
                auto db = ddb::open(f.local.root.string(), false);
                addToIndex(db.get(), {(f.local.root / "dir").string()});
                SyncManager(db.get()).setLastStamp(Dataset, db->getStamp());
            }
            f.edit("dir/a.txt");

            const auto out = f.pull(strategy);

            EXPECT_EQ(f.conflictsStopped, strategy == MergeStrategy::DontMerge);
            EXPECT_EQ(f.file("dir/a.txt"), EditedFilePull::Edit);
            EXPECT_FALSE(fs::exists(f.local.root / "dir" / "b.txt"));
            EXPECT_NE(f.indexedHash("dir"), "<missing>");
            EXPECT_NE(f.indexedHash("dir/a.txt"), "<missing>");
            EXPECT_EQ(out.find("C\tdir/b.txt"), std::string::npos) << out;
        }
    }

    // A conflict does not stop the other changes. The file that was applied and edited since is not
    // overwritten by the pull that settles the conflict: the index has what the Registry has for it.
    TEST(Pull, AFileAppliedByAPullThatStoppedKeepsTheEditMadeSince)
    {
        EditedFilePull f(TEST_NAME, {{"x.txt", "theirs x"}, {"y.txt", "theirs y"}}, {{"x.txt", "x"}, {"y.txt", "y"}});
        const auto staging = f.remote.ta.getFolder("staging");
        writeFile(staging / "x.txt", "theirs x");
        writeFile(staging / "y.txt", "theirs y");
        const auto zipFile = f.remote.ta.getPath("remote.zip");
        zipFolder(io::toUtf8(staging), io::toUtf8(zipFile));
        f.net.http.on("DOWNLOAD-POST", "/orgs/org/ds/ds/download", reply(200, slurp(zipFile)));
        f.edit("x.txt");

        f.pull(MergeStrategy::DontMerge);
        EXPECT_TRUE(f.conflictsStopped);
        EXPECT_EQ(f.file("x.txt"), EditedFilePull::Edit);
        EXPECT_EQ(f.file("y.txt"), "theirs y");
        EXPECT_FALSE(f.recorded());

        f.conflictsStopped = false;
        editSameSecond(f.local.root, "y.txt", "an edit of y");
        f.pull(MergeStrategy::KeepTheirs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(f.file("x.txt"), "theirs x");
        EXPECT_EQ(f.file("y.txt"), "an edit of y");
        EXPECT_TRUE(f.recorded());

        // and `ddb status` still shows it
        auto db = ddb::open(f.local.root.string(), false);
        std::vector<std::string> modified;
        statusIndex(db.get(), [&modified](const FileStatus status, const std::string &file)
                    { if (status == FileStatus::Modified) modified.push_back(file); });
        EXPECT_EQ(modified, std::vector<std::string>{"y.txt"});
    }

    // A file the user made where the Registry has a folder: p was a file of the last sync
    struct FileWhereTheRegistryHasAFolder : EditedFilePull
    {
        explicit FileWhereTheRegistryHasAFolder(const std::string &name)
            : EditedFilePull(name, {{"p/x.txt", "remote one"}}, {{"p", "alpha"}})
        {
            net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=p%2Fx.txt", reply(200, "remote one"));
            edit("p");
        }
    };

    TEST(Pull, AnEditedFileWhereTheRegistryHasAFolderIsAConflict)
    {
        FileWhereTheRegistryHasAFolder f(TEST_NAME);

        std::string out;
        ASSERT_NO_THROW(out = f.pull(MergeStrategy::DontMerge)); // no file system error

        EXPECT_TRUE(f.conflictsStopped);
        EXPECT_EQ(f.file("p"), EditedFilePull::Edit);
        EXPECT_NE(out.find("C\tp (a folder on the remote, and a file here)\n"), std::string::npos) << out;
        size_t lines = 0;
        for (auto at = out.find("C\t"); at != std::string::npos; at = out.find("C\t", at + 1))
            lines++;
        EXPECT_EQ(lines, 1u) << out;
        EXPECT_EQ(f.indexedHash("p/x.txt"), "<missing>");
        EXPECT_FALSE(f.recorded());
    }

    // The next push deletes the folder of the Registry
    TEST(Pull, KeepOursKeepsAnEditedFileWhereTheRegistryHasAFolder)
    {
        FileWhereTheRegistryHasAFolder f(TEST_NAME);

        f.pull(MergeStrategy::KeepOurs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(f.file("p"), EditedFilePull::Edit);
        EXPECT_EQ(f.indexedHash("p"), f.diskHash("p"));
        EXPECT_TRUE(f.recorded());
        std::ostringstream out;
        const auto stamp = f.push({"p"}, out);
        EXPECT_TRUE(hasEntry(stamp, "p", f.diskHash("p")));
        EXPECT_FALSE(hasEntry(stamp, "p/x.txt", ""));
    }

    // The user replaced a folder of the dataset by a file, and the Registry has a new file in the folder.
    // The index has the file in the place of the folder: it cannot have what was in the folder too, or the
    // Registry would refuse every push, with a file it has to write below a file.
    TEST(Pull, KeepOursKeepsAFileInThePlaceOfAFolderAndTheRegistryTakesThePush)
    {
        EditedFilePull f(TEST_NAME, {{"dir/a.txt", "alpha"}, {"dir/new.txt", "remote one"}}, {{"dir/a.txt", "alpha"}});
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=dir%2Fnew.txt", reply(200, "remote one"));
        fs::remove_all(f.local.root / "dir");
        writeFile(f.local.root / "dir", "mine");

        f.pull(MergeStrategy::KeepOurs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_EQ(f.file("dir"), "mine");
        EXPECT_EQ(f.indexedHash("dir"), f.diskHash("dir"));
        EXPECT_EQ(f.indexedHash("dir/a.txt"), "<missing>");
        std::ostringstream out;
        const auto stamp = f.push({"dir"}, out);

        // What the Registry does with the push
        DeltaApplication application;
        application.sourcePath = f.remote.root / ".ddb" / "tmp" / "push";
        application.mergeStrategy = MergeStrategy::KeepTheirs;
        writeFile(application.sourcePath / "dir", "mine");
        std::vector<Conflict> conflicts;
        ASSERT_NO_THROW(conflicts = applyDelta(getDelta(stamp, f.remoteStamp), f.remote.db.get(), application, out));
        EXPECT_TRUE(conflicts.empty());
        EXPECT_EQ(f.remote.db->getStampChecksum(), stamp["checksum"].get<std::string>());
        EXPECT_EQ(slurp(f.remote.root / "dir"), "mine");
    }

    TEST(Pull, KeepTheirsReplacesAnEditedFileWithTheFolderOfTheRegistry)
    {
        FileWhereTheRegistryHasAFolder f(TEST_NAME);

        f.pull(MergeStrategy::KeepTheirs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_TRUE(fs::is_directory(f.local.root / "p"));
        EXPECT_EQ(f.file("p/x.txt"), "remote one");
        EXPECT_NE(f.indexedHash("p/x.txt"), "<missing>");
        EXPECT_TRUE(f.recorded());
    }

    // An indexed file the disk does not have, which the pull keeps as it is (the user added a change and
    // then deleted the file): the pull still ends, and records itself
    TEST(Pull, AFileThatIsNotOnTheDiskAndIsNotRestoredIsNoError)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        {
            auto db = ddb::open(f.local.root.string(), false);
            writeFile(f.local.root / "a.txt", "alpha, changed and added");
            addToIndex(db.get(), {(f.local.root / "a.txt").string()});
        }
        fs::remove(f.local.root / "a.txt");

        const auto out = f.pull(MergeStrategy::KeepOurs);

        EXPECT_FALSE(f.conflictsStopped);
        EXPECT_NE(out.find("Pull completed"), std::string::npos) << out;
        EXPECT_FALSE(fs::exists(f.local.root / "a.txt"));
        EXPECT_NE(f.indexedHash(), "<missing>");
        EXPECT_TRUE(f.recorded());
    }

    // The checks are made when the delta is applied, after the download: an edit made while the
    // file was downloaded is seen
    TEST(Pull, AnEditMadeDuringTheDownloadIsSeen)
    {
        EditedFilePull f(TEST_NAME, {{"a.txt", "theirs"}});
        f.net.http.beforeAnswer = [&f](const std::string &method, const ddb::HttpRequest &)
        {
            if (method == "DOWNLOAD")
                f.edit();
        };

        const auto out = f.pull(MergeStrategy::DontMerge);

        EXPECT_TRUE(f.conflictsStopped);
        EXPECT_EQ(f.file(), EditedFilePull::Edit);
        EXPECT_NE(out.find("C\ta.txt (changed on the remote, and edited here and not added)"), std::string::npos) << out;
    }

    // =============================================================== pull: the id of the dataset

    // The user synced `a.txt` and `b.txt` with the dataset `recorded` ("" for a stamp of an older version)
    // of the Registry, and the Registry is at `current` now
    struct DatasetIdPull : PullFixture
    {
        DatasetIdPull(const std::string &name, const std::map<std::string, std::string> &remoteFiles,
                      const std::string &recorded, const std::string &current)
            : PullFixture(name, remoteFiles, {{"a.txt", "alpha"}, {"b.txt", "bravo"}})
        {
            {
                auto db = ddb::open(local.root.string(), false);
                SyncManager(db.get()).setLastStamp(Dataset, withDatasetId(db->getStamp(), recorded));
            }
            remoteStamp = withDatasetId(remoteStamp, current);
            net.http.on("GET", "/orgs/org/ds/ds/stamp", jsonReply(remoteStamp));
        }

        std::string pull(MergeStrategy strategy = MergeStrategy::DontMerge)
        {
            auto client = loggedIn();
            std::ostringstream out;
            pullDataset(client, local.root.string(), strategy, out);
            return out.str();
        }

        std::string recordedId()
        {
            auto db = ddb::open(local.root.string(), false);
            return datasetIdOf(SyncManager(db.get()).getLastStamp(Dataset));
        }
    };

    constexpr const char *RecreatedNote = "Note: the dataset at this address is not the dataset of the last sync";

    // The dataset was deleted and created again: the files it does not have are not files it deleted
    TEST(Pull, ADatasetCreatedAgainEmptyDeletesNothing)
    {
        DatasetIdPull f(TEST_NAME, {}, "old-id", "new-id");

        const auto out = f.pull();

        EXPECT_EQ(slurp(f.local.root / "a.txt"), "alpha");
        EXPECT_EQ(slurp(f.local.root / "b.txt"), "bravo");
        EXPECT_EQ(out.find("D\t"), std::string::npos) << out;
        EXPECT_NE(out.find(RecreatedNote), std::string::npos) << out;
        EXPECT_EQ(out.find("recorded by an older version"), std::string::npos) << out; // one note for one reason
        EXPECT_EQ(f.recordedId(), "new-id");
    }

    TEST(Pull, ADatasetCreatedAgainWithFilesAddsThem)
    {
        DatasetIdPull f(TEST_NAME, {{"a.txt", "alpha"}, {"c.txt", "gamma"}}, "old-id", "new-id");
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=c.txt", reply(200, "gamma"));

        const auto out = f.pull();

        EXPECT_EQ(slurp(f.local.root / "c.txt"), "gamma");
        EXPECT_EQ(slurp(f.local.root / "b.txt"), "bravo");
        EXPECT_NE(out.find(RecreatedNote), std::string::npos) << out;
        EXPECT_EQ(f.recordedId(), "new-id");
    }

    TEST(Pull, TheSameDatasetDeletesWhatTheRegistryDeleted)
    {
        DatasetIdPull f(TEST_NAME, {{"a.txt", "alpha"}}, "the-id", "the-id");

        const auto out = f.pull();

        EXPECT_FALSE(fs::exists(f.local.root / "b.txt"));
        EXPECT_NE(out.find("D\tb.txt"), std::string::npos) << out;
        EXPECT_EQ(out.find("Note:"), std::string::npos) << out;
        EXPECT_EQ(f.recordedId(), "the-id");
    }

    // A Registry that sends no id, and a last sync that has none, are as before
    TEST(Pull, WithoutAnIdOnOneSideTheLastSyncIsTheBaseline)
    {
        for (const auto &[recorded, current] : {std::pair<std::string, std::string>{"old-id", ""}, {"", "new-id"}})
        {
            SCOPED_TRACE(recorded + "/" + current);
            DatasetIdPull f(TEST_NAME + std::string(recorded.empty() ? "-norecorded" : "-nocurrent"), {{"a.txt", "alpha"}},
                            recorded, current);

            const auto out = f.pull();

            EXPECT_FALSE(fs::exists(f.local.root / "b.txt"));
            EXPECT_EQ(out.find("Note:"), std::string::npos) << out;
            EXPECT_EQ(f.recordedId(), current);
        }
    }

    // The conflicts of the pull are the ones of a first pull, and the id is not recorded until it ends
    TEST(Pull, APullOfADatasetCreatedAgainThatStopsOnAConflictDoesNotRecordTheId)
    {
        DatasetIdPull f(TEST_NAME, {{"a.txt", "theirs"}}, "old-id", "new-id");
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=a.txt", reply(200, "theirs"));
        auto client = f.loggedIn();
        std::ostringstream out;

        EXPECT_THROW(pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out), ConflictException);

        EXPECT_EQ(slurp(f.local.root / "a.txt"), "alpha");
        EXPECT_EQ(f.recordedId(), "old-id");
        EXPECT_NE(out.str().find("C\ta.txt (both modified)"), std::string::npos) << out.str();
    }

    // =============================================================== push / pull: the metadata of moved entries

    // A Registry with the dataset `remote`, which answers pushes and pulls from it and applies what is pushed as
    // a Registry does, and the dataset `local`, synced with it. Files: a.txt, b.txt, c.txt and dir/in.txt; a.txt
    // and dir have metadata.
    struct MovedMetaSync : RegistryFixture
    {
        IndexFixture remote;
        IndexFixture local;
        std::string metaOfFile, metaOfFolder; // ids
        // The requests to refuse: by the end of the path (after the dataset) and how many came before it since
        // the last login
        std::function<bool(const std::string &route, size_t before)> refuses;
        // The requests that are carried out, and whose answer is lost
        std::function<bool(const std::string &route, size_t before)> losesAnswerOf;
        // Runs once, after a commit: what somebody else does meanwhile
        std::function<void()> afterCommit;

        explicit MovedMetaSync(const std::string &name)
            : RegistryFixture(name), remote(name, "remote", true), local(name, "local", false)
        {
            for (const auto &[path, content] :
                 std::map<std::string, std::string>{{"a.txt", "alpha"}, {"b.txt", "bravo"}, {"c.txt", "charlie"}, {"dir/in.txt", "inside"}})
                writeFile(local.root / path, content);
            addToIndex(local.db.get(), {(local.root / "a.txt").string(), (local.root / "b.txt").string(),
                                        (local.root / "c.txt").string(), (local.root / "dir").string()});
            TagManager(local.db.get()).setTag(Tag);
            metaOfFile = addMeta(local, "a.txt");
            metaOfFolder = addMeta(local, "dir");
            servePush(net, {});
            net.http.beforeAnswer = [this](const std::string &method, const HttpRequest &request) { serve(method, request); };
            push();
        }

        static std::string addMeta(IndexFixture &ds, const std::string &path, const std::string &key = "notes")
        {
            return ds.db->getMetaManager()->add(key, "\"" + path + "\"", path, ds.root.string())["id"];
        }
        static std::string setMeta(IndexFixture &ds, const std::string &path, long long mtime)
        {
            const std::string id = ds.db->getMetaManager()->set("title", "\"" + path + "\"", path, ds.root.string())["id"];
            auto q = ds.db->query("UPDATE entries_meta SET mtime = ? WHERE id = ?");
            q->bind(1, mtime);
            q->bind(2, id);
            q->execute();
            return id;
        }
        static void move(IndexFixture &ds, const std::string &from, const std::string &to)
        {
            moveIndexedPath(ds.db.get(), (ds.root / from).string(), (ds.root / to).string());
        }
        static void write(IndexFixture &ds, const std::string &path, const std::string &content)
        {
            writeFile(ds.root / path, content);
            addToIndex(ds.db.get(), {(ds.root / path).string()});
        }
        static void swap(IndexFixture &ds, const std::string &first, const std::string &second)
        {
            move(ds, first, "tmp");
            move(ds, second, first);
            move(ds, "tmp", second);
        }
        static void swapFiles(IndexFixture &ds) { swap(ds, "a.txt", "b.txt"); }
        // The file or the folder `second` is moved to z, and `first` to its place
        static void chain(IndexFixture &ds, const std::string &first, const std::string &second)
        {
            move(ds, second, "z");
            move(ds, first, second);
        }
        // Another folder, with metadata of its own (the id), pushed. Empty folders when there is no file name.
        std::string addOtherFolder(const std::string &file = "x.txt")
        {
            if (file.empty())
            {
                removeFromIndex(local.db.get(), {(local.root / "dir" / "in.txt").string()});
                fs::remove(local.root / "dir" / "in.txt");
                fs::create_directories(local.root / "other");
                addToIndex(local.db.get(), {(local.root / "other").string()});
            }
            else
                write(local, "other/" + file, "other");
            const auto id = addMeta(local, "other");
            push();
            return id;
        }
        // id -> path
        static std::map<std::string, std::string> metaOf(IndexFixture &ds)
        {
            std::map<std::string, std::string> paths;
            for (const auto &meta : ds.db->getMetaManager()->dump())
                paths[meta["id"]] = meta["path"];
            return paths;
        }

        std::string push()
        {
            auto client = loggedIn();
            std::ostringstream out;
            pushDataset(client, local.root.string(), out);
            return out.str();
        }
        std::string pull(MergeStrategy strategy = MergeStrategy::DontMerge)
        {
            auto client = loggedIn();
            std::ostringstream out;
            pullDataset(client, local.root.string(), strategy, out);
            return out.str();
        }
        size_t rounds() const { return net.http.callsTo("POST", "/push/commit").size(); }
        json lastStamp() { return SyncManager(local.db.get()).getLastStamp(Dataset); }

        // Both have the same, with the metadata at the same paths, the last sync recorded is that, and neither
        // a pull nor a push changes anything
        void expectSynced()
        {
            const auto checksum = local.db->getStampChecksum();
            const auto meta = metaOf(local);
            EXPECT_EQ(remote.db->getStampChecksum(), checksum);
            EXPECT_EQ(metaOf(remote), meta);
            EXPECT_EQ(lastStamp()["checksum"], checksum);
            EXPECT_EQ(lastStamp()["meta"], local.db->getStamp()["meta"]);

            EXPECT_NE(pull().find("Everything up-to-date"), std::string::npos);
            push();
            EXPECT_EQ(rounds(), 1u);
            EXPECT_EQ(local.db->getStampChecksum(), checksum);
            EXPECT_EQ(remote.db->getStampChecksum(), checksum);
            EXPECT_EQ(metaOf(local), meta);
            EXPECT_EQ(metaOf(remote), meta);
            EXPECT_TRUE(net.http.unexpected.empty());
        }

    private:
        json delta;
        std::string pushedMeta;

        fs::path pushFolder() const { return remote.root / ".ddb" / "tmp" / "push"; }

        void serve(const std::string &method, const HttpRequest &request)
        {
            const std::string base = std::string(Url) + "/orgs/org/ds/ds";
            if (request.url.rfind(base, 0) != 0)
                return;
            const auto route = request.url.substr(base.size());
            const auto field = [&request](const std::string &name)
            {
                for (const auto &[k, v] : request.form)
                    if (k == name)
                        return v;
                return std::string();
            };
            const auto answer = [&](HttpResponse res) { net.http.on(method, "/orgs/org/ds/ds" + route, std::move(res)); };

            const auto before = net.http.callsTo(method, route).size() - 1;
            if (refuses && refuses(route, before))
                answer(problem(403, "Forbidden"));
            else if (route == "/stamp")
                answer(jsonReply(remote.db->getStamp()));
            else if (route == "/meta/dump")
                answer(jsonReply(remote.db->getMetaManager()->dump(json::parse(field("ids")))));
            else if (route.rfind("/download?path=", 0) == 0)
                answer(reply(200, slurp(remote.root / route.substr(route.find('=') + 1))));
            else if (route == "/push/init")
                answer(jsonReply(init(field("checksum"), json::parse(field("stamp")))));
            else if (route == "/push/meta")
            {
                pushedMeta = field("meta");
                answer(reply(200));
            }
            else if (route == "/push/upload")
            {
                const auto &sent = net.http.calls.back();
                writeFile(pushFolder() / sent.part("path"), sent.part("file"));
                answer(reply(200));
            }
            else if (route == "/push/commit")
            {
                commit();
                answer(reply(200));
            }
            if (losesAnswerOf && losesAnswerOf(route, before))
                answer(reply(502));
        }

        json init(const std::string &checksum, const json &stamp)
        {
            const auto ours = remote.db->getStamp();
            if (ours["checksum"] != checksum)
                return {{"pullRequired", true}};
            const auto d = getDelta(stamp, ours);
            const auto locals = computeDeltaLocals(d, remote.db.get(), "");
            json needed = json::array();
            for (const auto &add : d.adds)
                if (!add.isDirectory() && !locals.contains(add.hash))
                    needed.push_back(add.path);
            delta = d;
            pushedMeta = "[]";
            io::assureIsRemoved(pushFolder());
            return {{"neededFiles", needed}, {"neededMeta", d.metaAdds}, {"token", "push-token"}, {"pullRequired", false}};
        }

        void commit()
        {
            const auto d = delta.get<Delta>();
            fs::create_directories(pushFolder());
            computeDeltaLocals(d, remote.db.get(), pushFolder().string());
            DeltaApplication application;
            application.sourcePath = pushFolder();
            application.mergeStrategy = MergeStrategy::KeepTheirs;
            application.sourceMetaDump = json::parse(pushedMeta);
            std::ostringstream out;
            EXPECT_TRUE(applyDelta(d, remote.db.get(), application, out).empty());
            if (afterCommit)
                std::exchange(afterCommit, nullptr)();
        }
    };

    TEST(MovedMeta, APushOfMovedEntriesKeepsTheirMetadataOnTheRegistry)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.local, "a.txt", "moved/a2.txt");
        MovedMetaSync::move(f.local, "dir", "dir2");

        const auto out = f.push();

        EXPECT_EQ(f.rounds(), 2u);
        EXPECT_TRUE(f.net.http.callsTo("GET", "/stamp").empty());
        EXPECT_NE(out.find("Transferring metadata (2)\nPush completed\n"), std::string::npos) << out;
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote),
                  (std::map<std::string, std::string>{{f.metaOfFile, "moved/a2.txt"}, {f.metaOfFolder, "dir2"}}));
        f.expectSynced();
    }

    // Moved with a new file and new metadata: each is sent once
    TEST(MovedMeta, APushSendsTheNewAndTheMovedMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        MovedMetaSync::write(f.local, "new.txt", "new");
        const auto added = MovedMetaSync::addMeta(f.local, "b.txt");
        const auto addedToMoved = MovedMetaSync::addMeta(f.local, "a2.txt");

        f.push();

        const auto metaRequests = f.net.http.callsTo("POST", "/push/meta");
        ASSERT_EQ(metaRequests.size(), 2u);
        const auto first = json::parse(metaRequests[0].field("meta"));
        ASSERT_EQ(first.size(), 1u);
        EXPECT_EQ(first[0]["id"], added);
        EXPECT_EQ(json::parse(metaRequests[1].field("meta")).size(), 2u);
        EXPECT_EQ(f.net.http.callsTo("MULTIPART", "/push/upload").size(), 1u);
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote).at(addedToMoved), "a2.txt");
        f.expectSynced();
    }

    // What cannot be a move of metadata, or of none the dataset has
    TEST(MovedMeta, APushThatMovesNoMetadataIsOneRound)
    {
        const std::map<std::string, std::function<void(MovedMetaSync &)>> changes{
            {"move", [](MovedMetaSync &f) { MovedMetaSync::move(f.local, "b.txt", "b2.txt"); }},
            {"edit", [](MovedMetaSync &f) { MovedMetaSync::write(f.local, "a.txt", "edited"); }},
            {"edits", [](MovedMetaSync &f)
             { MovedMetaSync::write(f.local, "a.txt", "edited"); MovedMetaSync::write(f.local, "dir/in.txt", "too"); }},
            {"edit-and-add", [](MovedMetaSync &f)
             { MovedMetaSync::write(f.local, "a.txt", "edited"); MovedMetaSync::write(f.local, "new.txt", "new"); }},
            {"copy", [](MovedMetaSync &f) { MovedMetaSync::write(f.local, "new.txt", "alpha"); }},
            {"remove", [](MovedMetaSync &f)
             { removeFromIndex(f.local.db.get(), {(f.local.root / "c.txt").string()}); }},
            {"metadata", [](MovedMetaSync &f) { MovedMetaSync::addMeta(f.local, "a.txt"); }},
            {"none", [](MovedMetaSync &f)
             {
                 f.local.db->getMetaManager()->remove(f.metaOfFile);
                 f.local.db->getMetaManager()->remove(f.metaOfFolder);
                 MovedMetaSync::move(f.local, "a.txt", "a2.txt");
             }}};
        for (const auto &[name, change] : changes)
        {
            SCOPED_TRACE(name);
            MovedMetaSync f(TEST_NAME + std::string("-") + name);
            change(f);

            f.push();

            EXPECT_EQ(f.rounds(), 1u);
            EXPECT_EQ(f.net.http.callsTo("POST", "/push/init").size(), 1u);
            EXPECT_TRUE(f.net.http.callsTo("GET", "/stamp").empty());
            f.expectSynced();
        }
    }

    TEST(MovedMeta, APushOfAMovedAndEditedFileKeepsItsMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        MovedMetaSync::write(f.local, "a2.txt", "edited");

        f.push();

        EXPECT_EQ(MovedMetaSync::metaOf(f.remote).at(f.metaOfFile), "a2.txt");
        f.expectSynced();
    }

    // A file moved over another one, whose path is in both: also edited there, and when the two were equal, where
    // the delta has only the old path
    TEST(MovedMeta, APushOfAFileMovedOverAnotherKeepsItsMetadata)
    {
        for (const auto &content : {"", "edited", "alpha"})
        {
            SCOPED_TRACE(content);
            MovedMetaSync f(TEST_NAME + std::string("-") + content);
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000);
            MovedMetaSync::setMeta(f.local, "b.txt", 2000);
            if (content == std::string("alpha"))
                MovedMetaSync::write(f.local, "b.txt", content);
            f.push();
            moveEntry(f.local.db.get(), "a.txt", "b.txt");
            fs::rename(f.local.root / "a.txt", f.local.root / "b.txt");
            if (content == std::string("edited"))
                MovedMetaSync::write(f.local, "b.txt", content);

            f.push();

            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{
                          {f.metaOfFile, "b.txt"}, {titleOfA, "b.txt"}, {f.metaOfFolder, "dir"}}));
            f.expectSynced();
        }
    }

    // A path that is the source of a move and the destination of another: the Registry has metadata with the same
    // (singular) key at both, whichever is the newer
    TEST(MovedMeta, APushOfAChainOfMovesKeepsTheMetadata)
    {
        for (const long long newer : {1, -1, 0})
        {
            SCOPED_TRACE(newer);
            MovedMetaSync f(TEST_NAME + std::to_string(newer));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000 + newer);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            MovedMetaSync::chain(f.local, "a.txt", "b.txt");

            f.push();

            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{
                          {f.metaOfFile, "b.txt"}, {f.metaOfFolder, "dir"}, {titleOfA, "b.txt"}, {titleOfB, "z"}}));
            f.expectSynced();
        }
    }

    TEST(MovedMeta, APushOfTwoSwappedFilesSwapsTheirMetadata)
    {
        for (const long long newer : {1, -1, 0})
        {
            SCOPED_TRACE(newer);
            MovedMetaSync f(TEST_NAME + std::to_string(newer));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000 + newer);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            MovedMetaSync::swapFiles(f.local);

            f.push();

            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{
                          {f.metaOfFile, "b.txt"}, {f.metaOfFolder, "dir"}, {titleOfA, "b.txt"}, {titleOfB, "a.txt"}}));
            f.expectSynced();
        }
    }

    // Moved and edited, with a new file in its place: no content tells of the move, the metadata does. The new
    // file has new metadata with the same key, not newer by the second.
    TEST(MovedMeta, APushOfAMovedFileAndANewOneInItsPlaceKeepsTheMetadataOfBoth)
    {
        MovedMetaSync f(TEST_NAME);
        const auto title = MovedMetaSync::setMeta(f.local, "a.txt", 1000);
        f.push();
        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        MovedMetaSync::write(f.local, "a2.txt", "edited");
        MovedMetaSync::write(f.local, "a.txt", "new");
        const auto newTitle = MovedMetaSync::setMeta(f.local, "a.txt", 1000);

        f.push();

        EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{
                      {f.metaOfFile, "a2.txt"}, {title, "a2.txt"}, {newTitle, "a.txt"}, {f.metaOfFolder, "dir"}}));
        f.expectSynced();
    }

    // The folder `other` stays in the dataset, as another one: also when the two are empty, and the delta does not
    // name it or anything below it
    TEST(MovedMeta, APushOfAChainOfFolderMovesKeepsTheMetadata)
    {
        for (const auto &file : {"x.txt", ""})
        {
            SCOPED_TRACE(file);
            MovedMetaSync f(TEST_NAME + std::string("-") + file);
            const auto metaOfOther = f.addOtherFolder(file);
            MovedMetaSync::chain(f.local, "dir", "other");

            f.push();

            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{
                          {f.metaOfFile, "a.txt"}, {f.metaOfFolder, "other"}, {metaOfOther, "z"}}));
            f.expectSynced();
        }
    }

    // The two folders stay, with the other content: the delta has only what is below them
    TEST(MovedMeta, TwoSwappedFoldersSwapTheirMetadata)
    {
        for (const bool pushed : {true, false})
        {
            SCOPED_TRACE(pushed);
            MovedMetaSync f(TEST_NAME + std::string(pushed ? "-pushed" : "-pulled"));
            const auto metaOfOther = f.addOtherFolder();
            MovedMetaSync::swap(pushed ? f.local : f.remote, "dir", "other");

            if (pushed)
                f.push();
            else
                f.pull();

            EXPECT_EQ(MovedMetaSync::metaOf(pushed ? f.remote : f.local), (std::map<std::string, std::string>{
                          {f.metaOfFile, "a.txt"}, {f.metaOfFolder, "other"}, {metaOfOther, "dir"}}));
            f.expectSynced();
        }
    }

    // The commit is done and its answer is lost, in each round: a pull is required, and deletes nothing
    TEST(MovedMeta, APushWhoseCommitHasNoAnswerLosesNothing)
    {
        for (const size_t round : {0, 1})
        {
            SCOPED_TRACE(round);
            MovedMetaSync f(TEST_NAME + std::to_string(round));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 2000);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            f.local.db->getMetaManager()->remove(f.metaOfFolder);
            MovedMetaSync::move(f.local, "dir", "dir2");
            MovedMetaSync::chain(f.local, "a.txt", "b.txt");
            const std::map<std::string, std::string> all{{f.metaOfFile, "b.txt"}, {titleOfA, "b.txt"}, {titleOfB, "z"}};
            f.losesAnswerOf = [round](const std::string &route, size_t n) { return route == "/push/commit" && n == round; };

            EXPECT_THROW(f.push(), RegistryException);

            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), round == 0 ? (std::map<std::string, std::string>{}) : all);
            f.losesAnswerOf = nullptr;
            EXPECT_THROW(f.push(), PullRequiredException);
            f.pull();
            EXPECT_EQ(MovedMetaSync::metaOf(f.local), all); // what was removed here does not come back
            f.push();
            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), all);
            f.expectSynced();
        }
    }

    // The first commit is not done: the next push is in two rounds again, and a pull before it moves nothing back
    TEST(MovedMeta, APushWhoseFirstCommitIsRefusedIsHealedByTheNext)
    {
        for (const bool pullFirst : {false, true})
        {
            SCOPED_TRACE(pullFirst);
            MovedMetaSync f(TEST_NAME + std::string(pullFirst ? "-pulled" : ""));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 2000);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            MovedMetaSync::chain(f.local, "a.txt", "b.txt");
            MovedMetaSync::move(f.local, "dir", "dir2");
            const std::map<std::string, std::string> all{
                {f.metaOfFile, "b.txt"}, {titleOfA, "b.txt"}, {titleOfB, "z"}, {f.metaOfFolder, "dir2"}};
            f.refuses = [](const std::string &route, size_t) { return route == "/push/commit"; };

            EXPECT_THROW(f.push(), RegistryException);

            f.refuses = nullptr;
            if (pullFirst)
                f.pull();
            EXPECT_EQ(MovedMetaSync::metaOf(f.local), all);
            f.push();
            EXPECT_EQ(f.rounds(), 2u);
            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), all);
            f.expectSynced();
        }
    }

    // The last sync that an older version recorded may be one with another dataset of the Registry. A push that is
    // not done does not make it the one with this dataset: the pull from an empty one would delete the files
    TEST(MovedMeta, APushThatIsRefusedDoesNotTakeOverTheSyncOfAnOlderVersion)
    {
        MovedMetaSync f(TEST_NAME);
        const json older{{Url, f.lastStamp()}};
        writeFile(f.local.root / ".ddb" / SYNCFILE, older.dump());
        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        f.refuses = [](const std::string &route, size_t) { return route == "/push/commit"; };

        EXPECT_THROW(f.push(), RegistryException);

        EXPECT_EQ(json::parse(slurp(f.local.root / ".ddb" / SYNCFILE)), older);
        f.refuses = nullptr;
        removeFromIndex(f.remote.db.get(), {f.remote.root.string() + "/a.txt", f.remote.root.string() + "/b.txt",
                                            f.remote.root.string() + "/c.txt", f.remote.root.string() + "/dir"});
        f.pull();
        for (const auto *path : {"a2.txt", "b.txt", "c.txt", "dir/in.txt"})
            EXPECT_TRUE(fs::exists(f.local.root / path)) << path;
    }

    // A push that fails before the commit records nothing: metadata removed after it does not come back
    TEST(MovedMeta, APushThatFailsBeforeItsCommitRecordsNothing)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        MovedMetaSync::write(f.local, "new.txt", "new");
        const auto before = f.lastStamp();
        f.refuses = [](const std::string &route, size_t) { return route == "/push/upload"; };

        EXPECT_THROW(f.push(), RegistryException);

        EXPECT_EQ(f.lastStamp(), before);
        f.refuses = nullptr;
        f.local.db->getMetaManager()->remove(f.metaOfFile);
        f.pull();
        f.push();
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote), (std::map<std::string, std::string>{{f.metaOfFolder, "dir"}}));
        f.expectSynced();
    }

    // Somebody changes the dataset between the rounds, and removes metadata there: the push does not go over it,
    // and the pull that is required deletes here that metadata alone
    TEST(MovedMeta, APushThatSomebodyFollowsDoesNotPushAgainAndLosesNothing)
    {
        for (const bool entries : {true, false})
        {
            SCOPED_TRACE(entries);
            MovedMetaSync f(TEST_NAME + std::string(entries ? "-entries" : "-meta"));
            MovedMetaSync::move(f.local, "a.txt", "a2.txt");
            std::string theirs;
            f.afterCommit = [&f, &theirs, entries]
            {
                if (entries)
                    MovedMetaSync::write(f.remote, "theirs.txt", "theirs");
                theirs = MovedMetaSync::addMeta(f.remote, "c.txt");
                f.remote.db->getMetaManager()->remove(f.metaOfFolder);
            };

            EXPECT_THROW(f.push(), PullRequiredException);

            EXPECT_EQ(f.rounds(), 1u);
            EXPECT_THROW(f.push(), PullRequiredException);
            f.pull();
            EXPECT_EQ(f.local.db->getStamp()["entries"], f.remote.db->getStamp()["entries"]);
            const std::map<std::string, std::string> all{{f.metaOfFile, "a2.txt"}, {theirs, "c.txt"}};
            EXPECT_EQ(MovedMetaSync::metaOf(f.local), all);

            f.push(); // the metadata of the second round is new to the Registry
            EXPECT_EQ(f.rounds(), 1u);
            EXPECT_EQ(MovedMetaSync::metaOf(f.remote), all);
            f.expectSynced();
        }
    }

    // The second round fails, at each of its requests: the next push sends the metadata, and a pull before it
    // takes nothing as deleted
    TEST(MovedMeta, APushWhoseSecondRoundFailsIsHealedByTheNext)
    {
        for (const auto &route : {"/push/init", "/push/meta", "/push/commit"})
            for (const bool pullFirst : {false, true})
            {
                SCOPED_TRACE(std::string(route) + (pullFirst ? ", pull first" : ""));
                MovedMetaSync f(TEST_NAME + std::string(route).substr(6) + (pullFirst ? "-pulled" : ""));
                MovedMetaSync::move(f.local, "a.txt", "a2.txt");
                const size_t before = route == std::string("/push/meta") ? 0 : 1; // the first round sends no metadata
                f.refuses = [route, before](const std::string &r, size_t n) { return r == route && n == before; };

                EXPECT_THROW(f.push(), RegistryException);

                EXPECT_EQ(MovedMetaSync::metaOf(f.remote).count(f.metaOfFile), 0u);
                f.refuses = nullptr;
                if (pullFirst)
                    f.pull();
                EXPECT_EQ(MovedMetaSync::metaOf(f.local).at(f.metaOfFile), "a2.txt");
                f.push();
                EXPECT_EQ(f.rounds(), 1u);
                f.expectSynced();
                EXPECT_EQ(MovedMetaSync::metaOf(f.remote).at(f.metaOfFile), "a2.txt");
            }
    }

    // What changes in the dataset while it is pushed is not taken as pushed
    TEST(MovedMeta, AFileAddedDuringAPushIsOfTheNext)
    {
        MovedMetaSync f(TEST_NAME);
        f.afterCommit = [&f]
        {
            MovedMetaSync::write(f.local, "late.txt", "late");
        };
        f.push();
        f.push();
        EXPECT_TRUE(getEntry(f.remote.db.get(), "late.txt").has_value());
        f.expectSynced();
    }

    TEST(MovedMeta, APullOfMovedEntriesMovesTheirMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.remote, "a.txt", "moved/a2.txt");
        MovedMetaSync::move(f.remote, "dir", "dir2");
        const auto added = MovedMetaSync::addMeta(f.remote, "b.txt");

        f.pull();

        EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{
                      {f.metaOfFile, "moved/a2.txt"}, {f.metaOfFolder, "dir2"}, {added, "b.txt"}}));
        EXPECT_EQ(f.net.http.callsTo("POST", "/meta/dump").size(), 1u);
        f.expectSynced();
    }

    // Metadata the remote removed with its entry, or before it moved the entry, goes
    TEST(MovedMeta, APullOfRemovedEntriesRemovesTheirMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        f.remote.db->getMetaManager()->remove(f.metaOfFile);
        MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
        removeFromIndex(f.remote.db.get(), {(f.remote.root / "dir").string()});

        f.pull();

        EXPECT_TRUE(MovedMetaSync::metaOf(f.local).empty());
        EXPECT_TRUE(f.net.http.callsTo("POST", "/meta/dump").empty());
        f.expectSynced();
    }

    // A conflict elsewhere stops the pull after the old entries are gone: the pull that ends it has the metadata
    TEST(MovedMeta, APullWithConflictsDoesNotLoseTheMetadata)
    {
        for (const auto strategy : {MergeStrategy::KeepTheirs, MergeStrategy::KeepOurs})
        {
            SCOPED_TRACE(strategy);
            MovedMetaSync f(TEST_NAME + std::to_string(strategy));
            MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
            MovedMetaSync::move(f.remote, "dir", "dir2");
            MovedMetaSync::write(f.remote, "c.txt", "theirs");
            MovedMetaSync::write(f.local, "c.txt", "ours");

            EXPECT_THROW(f.pull(), ConflictException);
            EXPECT_THROW(f.pull(), ConflictException);
            EXPECT_FALSE(getEntry(f.local.db.get(), "a.txt").has_value());

            f.pull(strategy);
            EXPECT_EQ(MovedMetaSync::metaOf(f.local),
                      (std::map<std::string, std::string>{{f.metaOfFile, "a2.txt"}, {f.metaOfFolder, "dir2"}}));
            f.push();
            f.expectSynced();
            EXPECT_EQ(slurp(f.remote.root / "c.txt"), strategy == MergeStrategy::KeepOurs ? "ours" : "theirs");
        }
    }

    // The conflict is at the new path, where a file is not in the index: no metadata of no entry, and none lost
    TEST(MovedMeta, APullOfAMoveOverAnUntrackedFileDoesNotLoseTheMetadata)
    {
        for (const auto strategy : {MergeStrategy::KeepTheirs, MergeStrategy::KeepOurs})
        {
            SCOPED_TRACE(strategy);
            MovedMetaSync f(TEST_NAME + std::to_string(strategy));
            MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
            writeFile(f.local.root / "a2.txt", "untracked");

            EXPECT_THROW(f.pull(), ConflictException);
            EXPECT_EQ(MovedMetaSync::metaOf(f.local).count(f.metaOfFile), 0u);

            f.pull(strategy);
            EXPECT_EQ(MovedMetaSync::metaOf(f.local).at(f.metaOfFile), "a2.txt");
            f.push();
            f.expectSynced();
        }
    }

    // A pull that fails after it removed the old entries is completed by the next
    TEST(MovedMeta, APullThatFailsHalfWayDoesNotLoseTheMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
        removeFromIndex(f.remote.db.get(), {(f.remote.root / "dir").string()});
        fs::remove_all(f.remote.root / "dir");
        MovedMetaSync::write(f.remote, "dir", "a file");
        writeFile(f.local.root / "dir" / "mine.txt", "mine"); // --keep-theirs cannot replace the folder

        EXPECT_THROW(f.pull(MergeStrategy::KeepTheirs), FSException);
        EXPECT_FALSE(getEntry(f.local.db.get(), "a.txt").has_value());

        fs::remove(f.local.root / "dir" / "mine.txt");
        f.pull(MergeStrategy::KeepTheirs);
        EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{{f.metaOfFile, "a2.txt"}}));
        f.expectSynced();
    }

    // The old file is kept, with its metadata: the push that follows sends the file and deletes no metadata
    TEST(MovedMeta, KeepOursKeepsTheMetadataOfTheFileItKeeps)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
        MovedMetaSync::write(f.local, "a.txt", "ours");

        EXPECT_THROW(f.pull(), ConflictException);
        f.pull(MergeStrategy::KeepOurs);

        EXPECT_EQ(MovedMetaSync::metaOf(f.local).at(f.metaOfFile), "a.txt");
        f.push();
        EXPECT_EQ(slurp(f.remote.root / "a.txt"), "ours");
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote).count(f.metaOfFile), 1u);
        EXPECT_EQ(f.remote.db->getStampChecksum(), f.local.db->getStampChecksum());
        EXPECT_NE(f.pull().find("Everything up-to-date"), std::string::npos);
    }

    // Moved here too, to another path: the metadata is where it was moved here
    TEST(MovedMeta, APullOfAMoveOfAFileThatWasMovedHereKeepsTheMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
        MovedMetaSync::move(f.local, "a.txt", "mine.txt");

        f.pull();

        EXPECT_EQ(MovedMetaSync::metaOf(f.local).at(f.metaOfFile), "mine.txt");
        f.push();
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote).count(f.metaOfFile), 1u);
        EXPECT_EQ(f.remote.db->getStampChecksum(), f.local.db->getStampChecksum());
    }

    // The entry the remote gave the metadata to was removed here: no metadata of no entry
    TEST(MovedMeta, APullDoesNotRestoreTheMetadataOfAnEntryRemovedHere)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::addMeta(f.remote, "b.txt");
        removeFromIndex(f.local.db.get(), {(f.local.root / "b.txt").string()});
        fs::remove(f.local.root / "b.txt");

        f.pull();

        EXPECT_EQ(MovedMetaSync::metaOf(f.local),
                  (std::map<std::string, std::string>{{f.metaOfFile, "a.txt"}, {f.metaOfFolder, "dir"}}));
        f.push();
        f.expectSynced();
    }

    // A path that is the source of a move and the destination of another: files, where its content changes, and
    // folders, which the delta does not name or, when they are empty, has nothing below it
    TEST(MovedMeta, APullOfAChainOfMovesMovesTheMetadata)
    {
        for (const std::string kind : {"files", "folders", "empty-folders"})
            for (const long long newer : {1, -1})
            {
                SCOPED_TRACE(kind + std::to_string(newer));
                MovedMetaSync f(TEST_NAME + kind + std::to_string(newer));
                const bool files = kind == "files";
                if (!files)
                    f.addOtherFolder(kind == "folders" ? "x.txt" : "");
                const std::string first = files ? "a.txt" : "dir", second = files ? "b.txt" : "other";
                const auto titleOfFirst = MovedMetaSync::setMeta(f.local, first, 1000 + newer);
                const auto titleOfSecond = MovedMetaSync::setMeta(f.local, second, 1000);
                f.push();
                MovedMetaSync::chain(f.remote, first, second);

                f.pull();

                const auto meta = MovedMetaSync::metaOf(f.local);
                EXPECT_EQ(meta.at(titleOfFirst), second);
                EXPECT_EQ(meta.at(titleOfSecond), "z");
                EXPECT_EQ(meta.at(files ? f.metaOfFile : f.metaOfFolder), second);
                f.expectSynced();
            }
    }

    // A pull that cannot download has changed nothing: the metadata removed here after it is not taken as added on
    // the remote
    TEST(MovedMeta, APullThatCannotDownloadDoesNotBringBackMetadataRemovedAfterIt)
    {
        MovedMetaSync f(TEST_NAME);
        MovedMetaSync::move(f.remote, "a.txt", "a2.txt");
        MovedMetaSync::write(f.remote, "new.txt", "new");
        const auto before = f.lastStamp();
        f.refuses = [](const std::string &route, size_t) { return route.rfind("/download", 0) == 0; };

        EXPECT_THROW(f.pull(), RegistryException);

        EXPECT_EQ(f.lastStamp(), before);
        f.refuses = nullptr;
        f.local.db->getMetaManager()->remove(f.metaOfFile);
        f.pull();
        EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{{f.metaOfFolder, "dir"}}));
        f.push();
        EXPECT_EQ(MovedMetaSync::metaOf(f.remote), MovedMetaSync::metaOf(f.local));
        f.expectSynced();
    }

    // One of two files the remote swapped stays as it is here: its metadata stays with it, and no other goes there
    TEST(MovedMeta, KeepOursOfASwappedFileLosesNoMetadata)
    {
        for (const long long newer : {1, -1})
        {
            SCOPED_TRACE(newer);
            MovedMetaSync f(TEST_NAME + std::to_string(newer));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000 + newer);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            MovedMetaSync::swapFiles(f.remote);
            MovedMetaSync::write(f.local, "a.txt", "ours");

            f.pull(MergeStrategy::KeepOurs);

            EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{
                          {f.metaOfFile, "a.txt"}, {f.metaOfFolder, "dir"}, {titleOfA, "a.txt"}, {titleOfB, "b.txt"}}));
            f.push();
            EXPECT_EQ(f.remote.db->getStampChecksum(), f.local.db->getStampChecksum());
            EXPECT_EQ(MovedMetaSync::metaOf(f.remote).size(), 4u);
        }
    }

    // Two files swapped: both paths stay, with the other content. Also the metadata with a key that a path has
    // once, whichever of the two is the newer
    TEST(MovedMeta, APullOfTwoSwappedFilesSwapsTheirMetadata)
    {
        for (const long long newer : {1, -1, 0})
        {
            SCOPED_TRACE(newer);
            MovedMetaSync f(TEST_NAME + std::to_string(newer));
            const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000 + newer);
            const auto titleOfB = MovedMetaSync::setMeta(f.local, "b.txt", 1000);
            f.push();
            MovedMetaSync::swapFiles(f.remote);

            f.pull();

            EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{
                          {f.metaOfFile, "b.txt"}, {f.metaOfFolder, "dir"}, {titleOfA, "b.txt"}, {titleOfB, "a.txt"}}));
            EXPECT_EQ(slurp(f.local.root / "a.txt"), "bravo");
            f.expectSynced();
        }
    }

    // A file moved over another one with newer metadata of the same key: the one of the moved file is there
    TEST(MovedMeta, APullOfAMoveOverAFileTakesTheMetadataOfTheMovedOne)
    {
        MovedMetaSync f(TEST_NAME);
        const auto titleOfA = MovedMetaSync::setMeta(f.local, "a.txt", 1000);
        MovedMetaSync::setMeta(f.local, "b.txt", 2000);
        f.push();
        moveEntry(f.remote.db.get(), "a.txt", "b.txt"); // it replaces the entry
        fs::rename(f.remote.root / "a.txt", f.remote.root / "b.txt");

        f.pull();

        EXPECT_EQ(MovedMetaSync::metaOf(f.local), (std::map<std::string, std::string>{
                      {f.metaOfFile, "b.txt"}, {titleOfA, "b.txt"}, {f.metaOfFolder, "dir"}}));
        f.expectSynced();
    }

    // Pushed by one, pulled by another, which never sees the metadata removed
    TEST(MovedMeta, AMovePushedByOneAndPulledByAnotherKeepsTheMetadata)
    {
        MovedMetaSync f(TEST_NAME);
        std::ostringstream out;
        IndexFixture clone(TEST_NAME + std::string("-clone"), "clone", true);
        TagManager(clone.db.get()).setTag(Tag);
        for (const auto &path : {"a.txt", "b.txt", "c.txt", "dir/in.txt"})
            writeFile(clone.root / path, slurp(f.local.root / path));
        addToIndex(clone.db.get(), {(clone.root / "a.txt").string(), (clone.root / "b.txt").string(),
                                    (clone.root / "c.txt").string(), (clone.root / "dir").string()});
        auto client = f.loggedIn();
        pullDataset(client, clone.root.string(), MergeStrategy::DontMerge, out);
        EXPECT_EQ(MovedMetaSync::metaOf(clone), MovedMetaSync::metaOf(f.local));

        MovedMetaSync::move(f.local, "a.txt", "a2.txt");
        MovedMetaSync::move(f.local, "dir", "dir2");
        f.push();
        pullDataset(client, clone.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(MovedMetaSync::metaOf(clone), MovedMetaSync::metaOf(f.local));
        EXPECT_EQ(clone.db->getStampChecksum(), f.remote.db->getStampChecksum());
        f.expectSynced();
    }

    TEST(Pull, SameFilesOnBothSidesAreNotAConflict)
    {
        PullFixture f(TEST_NAME, {{"same.txt", "same"}}, {{"same.txt", "same"}}, true, false);
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(out.str().find("C\t"), std::string::npos) << out.str();
        EXPECT_TRUE(f.net.http.callsTo("DOWNLOAD", "same.txt").empty());
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_EQ(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
    }

    TEST(Pull, SeveralNewFilesComeInOneArchive)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "one"}, {"r2.txt", "two two"}});
        const auto zipFile = f.remote.ta.getPath("remote.zip");
        // The archive the Registry would build for the two paths
        const auto staging = f.remote.ta.getFolder("staging");
        writeFile(staging / "r1.txt", "one");
        writeFile(staging / "r2.txt", "two two");
        zipFolder(io::toUtf8(staging), io::toUtf8(zipFile));
        f.net.http.on("DOWNLOAD-POST", "/orgs/org/ds/ds/download", reply(200, slurp(zipFile)));
        auto client = f.loggedIn();
        std::ostringstream out;

        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);

        EXPECT_EQ(slurp(f.local.root / "r1.txt"), "one");
        EXPECT_EQ(slurp(f.local.root / "r2.txt"), "two two");
        EXPECT_EQ(f.net.http.callsTo("DOWNLOAD-POST", "/download").at(0).field("path"), "r1.txt,r2.txt");
    }

    TEST(Pull, AFileTheDatasetAlreadyHasIsNotDownloaded)
    {
        PullFixture f(TEST_NAME, {{"same.txt", "same"}, {"new.txt", "new"}}, {{"copy.txt", "same"}});
        f.net.http.on("DOWNLOAD", "/orgs/org/ds/ds/download?path=new.txt", reply(200, "new"));
        auto client = f.loggedIn();
        std::ostringstream out;
        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);
        EXPECT_EQ(slurp(f.local.root / "same.txt"), "same");
        EXPECT_EQ(slurp(f.local.root / "new.txt"), "new");
        EXPECT_EQ(f.net.http.callsTo("DOWNLOAD", "/download?path=same.txt").size(), 0u); // linked from copy.txt
        EXPECT_EQ(f.net.http.callsTo("DOWNLOAD", "/download?path=new.txt").size(), 1u);
    }

    TEST(Pull, NothingNewIsUpToDate)
    {
        PullFixture f(TEST_NAME, {});
        auto client = f.loggedIn();
        std::ostringstream out;
        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);
        EXPECT_NE(out.str().find("Everything up-to-date"), std::string::npos) << out.str();
        EXPECT_EQ(f.net.http.calls.size(), 1u); // the stamp
    }

    TEST(Pull, AFailedDownloadChangesNothingAndDoesNotRecordAPull)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "remote one"}});
        f.net.http.on("DOWNLOAD", "/download?path=r1.txt", problem(500, "Internal Server Error", "storage offline"));
        auto client = f.loggedIn();
        std::ostringstream out;
        try
        {
            pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);
            FAIL();
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(), "Error response from registry: storage offline");
        }
        EXPECT_FALSE(fs::exists(f.local.root / "r1.txt"));
        auto db = ddb::open(f.local.root.string(), false);
        EXPECT_NE(SyncManager(db.get()).getLastStamp(Dataset)["checksum"], f.remoteStamp["checksum"]);
    }

    TEST(Pull, TheStampIsReadWithAGetThatIsTriedAgainOn5xx)
    {
        PullFixture f(TEST_NAME, {});
        f.net.http.on("GET", "/orgs/org/ds/ds/stamp", {problem(503, "Busy"), jsonReply(f.remoteStamp)});
        auto client = f.loggedIn();
        std::ostringstream out;
        pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out);
        EXPECT_EQ(f.net.http.callsTo("GET", "/stamp").size(), 2u);
        EXPECT_EQ(f.net.sleeps.size(), 1u);
    }

    TEST(Pull, A401OnTheStampIsAnAuthError)
    {
        PullFixture f(TEST_NAME, {});
        f.net.http.on("GET", "/orgs/org/ds/ds/stamp", problem(401, "Unauthorized"));
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out), AuthException);
    }

    TEST(Pull, ADatasetWithoutATagCannotBePulled)
    {
        PullFixture f(TEST_NAME, {}, {}, false);
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(pullDataset(client, f.local.root.string(), MergeStrategy::DontMerge, out), IndexException);
        EXPECT_TRUE(f.net.http.calls.empty());
    }

    TEST(Clone, IndexesTagsAndPullsIntoAnEmptyFolder)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "remote one"}});
        f.net.http.on("DOWNLOAD", "/download?path=r1.txt", reply(200, "remote one"));
        auto client = f.loggedIn();
        const auto target = f.local.ta.getPath("cloned");
        std::ostringstream out;

        cloneDataset(client, "org", "ds", io::toUtf8(target), out);

        EXPECT_EQ(slurp(target / "r1.txt"), "remote one");
        auto db = ddb::open(io::toUtf8(target), false);
        EXPECT_EQ(TagManager(db.get()).getTag(), "https://registry.test/org/ds");
    }

    TEST(Clone, ANonEmptyFolderIsRefusedBeforeAnyRequest)
    {
        PullFixture f(TEST_NAME, {{"r1.txt", "x"}});
        auto client = f.loggedIn();
        std::ostringstream out;
        EXPECT_THROW(cloneDataset(client, "org", "ds", io::toUtf8(f.local.root), out), FSException);
        EXPECT_TRUE(f.net.http.calls.empty());
    }

    // =============================================================== share

    struct ShareFixture : RegistryFixture
    {
        fs::path folder;

        explicit ShareFixture(const std::string &name) : RegistryFixture(name)
        {
            folder = ta.getFolder("files");
            writeFile(folder / "a.txt", "alpha");
            writeFile(folder / "sub" / "b.txt", "beta beta");
            net.http.on("POST", "/share/init", jsonReply({{"token", "share-token"}}));
            net.http.on("MULTIPART", "/share/upload/share-token", jsonReply({{"hash", "h"}}));
            net.http.on("POST", "/share/commit/share-token", jsonReply({{"url", "/r/share-token"}}));
        }
    };

    TEST(ShareClient, InitUploadCommit)
    {
        ShareFixture f(TEST_NAME);
        auto client = f.loggedIn();
        ShareClient share(&client);

        share.Init("org/ds", "secret");
        const auto init = f.net.http.callsTo("POST", "/share/init").at(0);
        EXPECT_EQ(init.header("Authorization"), "Bearer tok-1");
        EXPECT_EQ(init.field("tag"), "org/ds");
        EXPECT_EQ(init.field("password"), "secret");

        std::vector<std::pair<size_t, size_t>> progress;
        f.net.http.progressEvents = {HttpProgress{0, 0, 100, 40}};
        share.Upload("sub/b.txt", f.folder / "sub" / "b.txt", [&](std::string &name, size_t tx, size_t total) {
            EXPECT_EQ(name, "b.txt");
            progress.emplace_back(tx, total);
            return true;
        });
        const auto up = f.net.http.callsTo("MULTIPART", "/share/upload/share-token").at(0);
        EXPECT_EQ(up.part("path"), "sub/b.txt");
        EXPECT_EQ(up.part("file"), "beta beta");
        // A large file on a slow link must get through: no cap on the whole transfer, only on
        // opening the connection and on a transfer that stopped moving
        EXPECT_EQ(up.request.limits.total, std::chrono::milliseconds(0));
        EXPECT_GT(up.request.limits.connect, std::chrono::milliseconds(0));
        EXPECT_GT(up.request.limits.stall, std::chrono::milliseconds(0));
        EXPECT_EQ(up.header("Authorization"), "Bearer tok-1");
        ASSERT_EQ(progress.size(), 1u);
        EXPECT_EQ(progress[0], std::make_pair(size_t(40), size_t(100)));

        EXPECT_EQ(share.Commit(), "https://registry.test/r/share-token");
        EXPECT_TRUE(f.net.http.callsTo("POST", "/share/commit/share-token").at(0).request.form.empty());
    }

    TEST(ShareClient, UploadAndCommitNeedInit)
    {
        ShareFixture f(TEST_NAME);
        auto client = f.loggedIn();
        ShareClient share(&client);
        EXPECT_THROW(share.Upload("a.txt", f.folder / "a.txt"), InvalidArgsException);
        EXPECT_THROW(share.Commit(), InvalidArgsException);
        EXPECT_TRUE(f.net.http.calls.empty());
    }

    TEST(ShareClient, ErrorsOfEachStep)
    {
        {
            ShareFixture f(std::string(TEST_NAME) + "A");
            f.net.http.on("POST", "/share/init", problem(401, "Unauthorized"));
            auto client = f.loggedIn();
            ShareClient share(&client);
            EXPECT_THROW(share.Init("org/ds", ""), AuthException);
        }
        {
            ShareFixture f(std::string(TEST_NAME) + "B");
            f.net.http.on("POST", "/share/init", reply(200, "{}"));
            auto client = f.loggedIn();
            ShareClient share(&client);
            EXPECT_THROW(share.Init("org/ds", ""), RegistryException);
        }
        {
            ShareFixture f(std::string(TEST_NAME) + "C");
            f.net.http.on("MULTIPART", "/share/upload/share-token", problem(413, "Payload Too Large", "File too large", true));
            auto client = f.loggedIn();
            ShareClient share(&client);
            share.Init("org/ds", "");
            try
            {
                share.Upload("a.txt", f.folder / "a.txt");
                FAIL();
            }
            catch (const RegistryException &e)
            {
                EXPECT_STREQ(e.what(), "Error response from registry: File too large");
            }
        }
        {
            ShareFixture f(std::string(TEST_NAME) + "D");
            f.net.http.on("MULTIPART", "/share/upload/share-token", reply(200, "{}"));
            auto client = f.loggedIn();
            ShareClient share(&client);
            share.Init("org/ds", "");
            EXPECT_THROW(share.Upload("a.txt", f.folder / "a.txt"), RegistryException);
        }
        {
            ShareFixture f(std::string(TEST_NAME) + "E");
            f.net.http.on("POST", "/share/commit/share-token", transportFailure());
            auto client = f.loggedIn();
            ShareClient share(&client);
            share.Init("org/ds", "");
            EXPECT_THROW(share.Commit(), RegistryException);
            EXPECT_EQ(f.net.http.callsTo("POST", "/share/commit/share-token").size(), 1u); // not tried again
        }
    }

    // The request the tests make: the files (as paths under cwd), a Registry tag and a password
    ShareRequest shareOf(std::vector<std::string> input, const std::string &tag, const std::string &cwd = "")
    {
        ShareRequest request;
        request.input = std::move(input);
        request.tag = tag;
        request.cwd = cwd;
        return request;
    }

    TEST(ShareService, SharesThroughALoginWithTheProvidersCredentials)
    {
        ShareFixture f(TEST_NAME);
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        ShareService service(f.net.deps());

        const auto url = service.share(shareOf({io::toUtf8(f.folder / "a.txt"), io::toUtf8(f.folder / "sub" / "b.txt")},
                                                     "registry.test/org/ds", io::toUtf8(f.folder)),
                                       provider);

        EXPECT_EQ(url, "https://registry.test/r/share-token");
        EXPECT_EQ(provider.asked, 1);
        const auto uploads = f.net.http.callsTo("MULTIPART", "/share/upload/share-token");
        ASSERT_EQ(uploads.size(), 2u);
        EXPECT_EQ(uploads[0].part("path"), "a.txt");
        EXPECT_EQ(uploads[1].part("path"), "sub/b.txt");
        // login, init, two uploads, commit: one login only
        EXPECT_EQ(f.net.http.callsTo("POST", "/users/authenticate").size(), 1u);
        EXPECT_EQ(f.net.http.callsTo("POST", "/share/init").at(0).field("tag"), "org/ds");
    }

    TEST(ShareService, SavedCredentialsAreUsedWithoutAsking)
    {
        ShareFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        ScriptedCredentials provider;
        ShareService service(f.net.deps());
        service.share(shareOf({io::toUtf8(f.folder / "a.txt")}, "registry.test/org/ds", io::toUtf8(f.folder)), provider);
        EXPECT_EQ(provider.asked, 0);
    }

    // The non-interactive case: nothing is asked, and only the probe reaches the server
    TEST(ShareService, AProviderThatCannotAskStopsTheShareBeforeAnyRequest)
    {
        ShareFixture f(TEST_NAME);
        ScriptedCredentials provider;
        provider.refuse = true;
        ShareService service(f.net.deps());
        EXPECT_THROW(service.share(shareOf({io::toUtf8(f.folder / "a.txt")}, "registry.test/org/ds", io::toUtf8(f.folder)), provider),
                     AuthException);
        EXPECT_EQ(f.sent(), std::vector<std::string>{"GET /sys/version"});
    }

    // `ddb share -s <server>` and the default tag: a server only, and a dataset with a random name
    // in the personal organization (the init has no tag)
    TEST(ShareService, AServerOnlySharesIntoANewDatasetOfThePersonalOrganization)
    {
        for (const std::string tag : {"registry.test//", "https://registry.test//", "https://registry.test",
                                      "https://registry.test/", "REGISTRY.test:443//"})
        {
            ShareFixture f(TEST_NAME);
            ScriptedCredentials provider({AuthCredentials("alice", "pw")});
            ShareService service(f.net.deps());

            const auto url = service.share(shareOf({io::toUtf8(f.folder / "a.txt")}, tag, io::toUtf8(f.folder)), provider);

            EXPECT_EQ(url, "https://registry.test/r/share-token") << tag;
            EXPECT_EQ(provider.askedFor, std::vector<std::string>{Url}) << tag;
            const auto init = f.net.http.callsTo("POST", "/share/init");
            ASSERT_EQ(init.size(), 1u) << tag;
            EXPECT_EQ(init[0].field("tag"), "") << tag;
            EXPECT_TRUE(f.net.http.unexpected.empty()) << tag;
        }
    }

    // A Registry that does not answer: the transport error, before anybody is asked
    TEST(ShareService, AnUnreachableRegistryFailsBeforeTheProviderIsAsked)
    {
        ShareFixture f(TEST_NAME);
        f.net.http.on("GET", "/sys/version", transportFailure());
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        ShareService service(f.net.deps());
        try
        {
            service.share(shareOf({io::toUtf8(f.folder / "a.txt")}, "registry.test/org/ds", io::toUtf8(f.folder)), provider);
            FAIL() << "shared to an unreachable registry";
        }
        catch (const RegistryException &e)
        {
            EXPECT_STREQ(e.what(), "could not connect to https://registry.test: Connection refused");
        }
        EXPECT_EQ(provider.asked, 0);
        EXPECT_EQ(f.sent(), std::vector<std::string>{"GET /sys/version"});
    }

    // The token was revoked: the Registry answers 401 to the upload. The credentials are asked
    // for and the share starts again from its init
    TEST(ShareService, A401InTheMiddleAsksAndSharesAgain)
    {
        ShareFixture f(TEST_NAME);
        f.net.credentials.saveCredentials(Url, AuthCredentials("alice", "pw"));
        f.net.http.on("MULTIPART", "/share/upload/share-token", {problem(401, "Unauthorized"), jsonReply({{"hash", "h"}})});
        ScriptedCredentials provider({AuthCredentials("alice", "pw")});
        ShareService service(f.net.deps());
        const auto url = service.share(shareOf({io::toUtf8(f.folder / "a.txt")}, "registry.test/org/ds", io::toUtf8(f.folder)), provider);
        EXPECT_EQ(url, "https://registry.test/r/share-token");
        EXPECT_EQ(provider.asked, 1);
        EXPECT_EQ(f.net.http.callsTo("POST", "/share/init").size(), 2u);
    }

    TEST(ShareService, NothingToShareFailsBeforeAnyLogin)
    {
        ShareFixture f(TEST_NAME);
        ScriptedCredentials provider;
        ShareService service(f.net.deps());
        EXPECT_THROW(service.share(shareOf({}, "registry.test/org/ds"), provider), InvalidArgsException);
        EXPECT_THROW(service.share(shareOf({io::toUtf8(f.folder / "missing.txt")}, "registry.test/org/ds", io::toUtf8(f.folder)), provider),
                     InvalidArgsException);
        EXPECT_EQ(provider.asked, 0);
        EXPECT_TRUE(f.net.http.calls.empty());
    }
}
