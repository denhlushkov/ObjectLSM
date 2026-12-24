// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The S3 store (lsm/s3_object_store.h) against the fake S3 service of
// tests/fake_s3.h: the requests each call makes, multipart uploads,
// retries and the waits between them, lost answers, a clock that is off,
// the answers that are errors, answers it cannot trust, and the libcurl
// client over TCP (tests/http_test_server.h). The contract of
// lsm/object_store.h runs against the S3 store in object_store_test.cc.
#include "lsm/s3_object_store.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "fake_s3.h"
#include "lsm/http.h"
#include "lsm/object_store.h"
#include "objstore/s3_object_store.h"
#include "test_util.h"
#include "util/random.h"
#if defined(LSM_TEST_WITH_CURL)
#include "http_test_server.h"
#endif

namespace lsm {
namespace {

using test::FakeS3;
using test::HttpFault;

constexpr const char* kBucket = "bucket";
constexpr size_t kPart = 1024;  // small parts keep the tests fast

// An HttpClient that answers with a fixed response, or forwards.
class ScriptedHttp final : public HttpClient {
 public:
  explicit ScriptedHttp(std::shared_ptr<HttpClient> next = nullptr)
      : next_(std::move(next)) {}

  // Answers requests whose method and URL contain `match` with `response`.
  void Answer(std::string match, HttpResponse response) {
    std::lock_guard<std::mutex> l(mu_);
    match_ = std::move(match);
    response_ = std::move(response);
  }

  Status Send(const HttpRequest& request, HttpResponse* response) override {
    {
      std::lock_guard<std::mutex> l(mu_);
      sent_.push_back(request.method + " " + request.url);
      if (!match_.empty() &&
          (request.method + " " + request.url).find(match_) !=
              std::string::npos) {
        *response = response_;
        return Status::OK();
      }
    }
    if (next_ == nullptr) {
      return Status::IOError("no service");
    }
    return next_->Send(request, response);
  }

  std::vector<std::string> sent() const {
    std::lock_guard<std::mutex> l(mu_);
    return sent_;
  }

 private:
  const std::shared_ptr<HttpClient> next_;
  mutable std::mutex mu_;
  std::string match_;
  HttpResponse response_;
  std::vector<std::string> sent_;
};

class S3StoreTest : public ::testing::Test {
 protected:
  S3StoreTest() {
    FakeS3::Options fake_options;
    fake_options.min_part_size = kPart;
    fake_ = std::make_shared<FakeS3>(fake_options);
    fake_->CreateBucket(kBucket);
    options_.endpoint = "http://s3.test:9000";
    options_.bucket = kBucket;
    options_.credentials = {"AKIDFAKE", "fake/secret+key", ""};
    options_.http = fake_;
    options_.part_size = kPart;
    hooks_.min_part_size = kPart;
    hooks_.seed = 7;
    hooks_.sleep = [this](int ms) {
      std::lock_guard<std::mutex> l(sleeps_mu_);
      sleeps_.push_back(ms);
    };
  }

  void Open() { ASSERT_OK(s3::NewS3ObjectStore(options_, hooks_, &store_)); }

  std::string GetOrDie(const std::string& key) {
    std::string data;
    EXPECT_OK(store_->Get(key, &data)) << key;
    return data;
  }

  std::vector<int> Sleeps() {
    std::lock_guard<std::mutex> l(sleeps_mu_);
    return sleeps_;
  }

  // Each request whose number is in `faulty` gets `fault`.
  void FailRequests(std::vector<int> faulty, HttpFault fault) {
    fake_->SetFault([faulty, fault](const HttpRequest&, int i) {
      return std::find(faulty.begin(), faulty.end(), i) != faulty.end()
                 ? fault
                 : HttpFault::kNone;
    });
  }

  std::shared_ptr<FakeS3> fake_;
  S3Options options_;
  s3::StoreHooks hooks_;
  std::unique_ptr<ObjectStore> store_;
  std::mutex sleeps_mu_;
  std::vector<int> sleeps_;
};

// ----------------------------------------------------------------- options

TEST_F(S3StoreTest, OptionsAreChecked) {
  const S3Options good = options_;
  const std::vector<std::function<void(S3Options*)>> bad = {
      [](S3Options* o) { o->endpoint = ""; },
      [](S3Options* o) { o->endpoint = "s3.test"; },
      [](S3Options* o) { o->endpoint = "ftp://s3.test"; },
      [](S3Options* o) { o->endpoint = "http://s3.test/path"; },
      [](S3Options* o) { o->endpoint = "http://s3.test/?x=1"; },
      [](S3Options* o) { o->endpoint = "http://s3.test?x=1"; },
      [](S3Options* o) { o->bucket = ""; },
      [](S3Options* o) { o->bucket = "a/b"; },
      [](S3Options* o) { o->bucket = "a b"; },
      [](S3Options* o) { o->region = ""; },
      [](S3Options* o) { o->credentials.access_key_id = ""; },
      [](S3Options* o) { o->credentials.secret_access_key = ""; },
      [](S3Options* o) { o->max_attempts = 0; },
      [](S3Options* o) { o->max_attempts = kMaxS3Attempts + 1; },
      [](S3Options* o) { o->initial_backoff_ms = 0; },
      [](S3Options* o) { o->max_backoff_ms = 0; },
      [](S3Options* o) { o->max_backoff_ms = 600001; },
      [](S3Options* o) { o->initial_backoff_ms = o->max_backoff_ms + 1; },
      [](S3Options* o) { o->part_size = kPart - 1; },
      [](S3Options* o) { o->part_size = kMaxS3PartSize + 1; },
      [](S3Options* o) { o->upload_parallelism = 0; },
      [](S3Options* o) { o->upload_parallelism = kMaxS3UploadParallelism + 1; },
      [](S3Options* o) { o->sign_payload = false; },  // over http
  };
  for (size_t i = 0; i < bad.size(); ++i) {
    S3Options options = good;
    bad[i](&options);
    std::unique_ptr<ObjectStore> store;
    EXPECT_INVALID_ARGUMENT(s3::NewS3ObjectStore(options, hooks_, &store)) << i;
    EXPECT_EQ(store, nullptr);
  }
  // The public factory keeps S3's smallest part.
  std::unique_ptr<ObjectStore> store;
  EXPECT_INVALID_ARGUMENT(NewS3ObjectStore(good, &store));
  S3Options large = good;
  large.part_size = kMinS3PartSize;
  EXPECT_OK(NewS3ObjectStore(large, &store));
  // Credentials may come from a provider alone.
  S3Options provided = good;
  provided.credentials = {};
  provided.credentials_provider = [](S3Credentials* c) {
    *c = {"AKIDFAKE", "fake/secret+key", ""};
    return Status::OK();
  };
  EXPECT_OK(s3::NewS3ObjectStore(provided, hooks_, &store));
  s3::StoreHooks hooks = hooks_;
  hooks.list_page_size = 0;
  EXPECT_INVALID_ARGUMENT(s3::NewS3ObjectStore(good, hooks, &store));
  hooks.list_page_size = 1001;
  EXPECT_INVALID_ARGUMENT(s3::NewS3ObjectStore(good, hooks, &store));
  for (const int size : {0, 1001}) {
    hooks = hooks_;
    hooks.delete_batch_size = size;
    EXPECT_INVALID_ARGUMENT(s3::NewS3ObjectStore(good, hooks, &store));
  }
}

TEST_F(S3StoreTest, WithoutAnHttpClientItNeedsLibcurl) {
  options_.http = nullptr;
  options_.part_size = kMinS3PartSize;
  std::unique_ptr<ObjectStore> store;
  const Status s = NewS3ObjectStore(options_, &store);
  if (CurlHttpClientAvailable()) {
    EXPECT_OK(s);
  } else {
    EXPECT_NOT_SUPPORTED(s);
    std::unique_ptr<HttpClient> client;
    EXPECT_NOT_SUPPORTED(NewCurlHttpClient(CurlHttpOptions(), &client));
    EXPECT_EQ(client, nullptr);
  }
}

// ---------------------------------------------------------------- requests

TEST_F(S3StoreTest, EachCallIsOneRequest) {
  Open();
  ASSERT_OK(store_->Put("a/b c", "data"));
  EXPECT_EQ(fake_->Count("PutObject"), 1);
  EXPECT_EQ(GetOrDie("a/b c"), "data");
  EXPECT_EQ(fake_->Count("GetObject"), 1);
  std::string part;
  ASSERT_OK(store_->GetRange("a/b c", 1, 2, &part));
  EXPECT_EQ(part, "at");
  EXPECT_EQ(fake_->Count("GetObject"), 2);
  uint64_t size = 0;
  ASSERT_OK(store_->GetSize("a/b c", &size));
  EXPECT_EQ(size, 4u);
  EXPECT_EQ(fake_->Count("HeadObject"), 1);
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("a/", "", &list));
  EXPECT_EQ(list, (std::vector<ObjectInfo>{{"a/b c", 4}}));
  EXPECT_EQ(fake_->Count("ListObjectsV2"), 1);
  ASSERT_OK(store_->Delete("a/b c"));
  EXPECT_EQ(fake_->Count("DeleteObject"), 1);
  EXPECT_EQ(fake_->Count(), 6);
  EXPECT_TRUE(Sleeps().empty());
  EXPECT_EQ(fake_->Objects(kBucket).size(), 0u);
}

TEST_F(S3StoreTest, AnEmptyRangeOnlyChecksTheObject) {
  Open();
  ASSERT_OK(store_->Put("k", "v"));
  std::string data = "stale";
  ASSERT_OK(store_->GetRange("k", 0, 0, &data));
  EXPECT_EQ(data, "");
  EXPECT_NOT_FOUND(store_->GetRange("missing", 0, 0, &data));
  EXPECT_EQ(fake_->Count("HeadObject"), 2);
  EXPECT_EQ(fake_->Count("GetObject"), 0);
}

TEST_F(S3StoreTest, VirtualHostedStyleNamesTheBucketInTheHost) {
  options_.virtual_hosted_style = true;
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  options_.http = scripted;
  Open();
  ASSERT_OK(store_->Put("k/x", "v"));
  EXPECT_EQ(GetOrDie("k/x"), "v");
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("", "", &list));
  EXPECT_EQ(list.size(), 1u);
  const auto sent = scripted->sent();
  ASSERT_EQ(sent.size(), 3u);
  EXPECT_EQ(sent[0], "PUT http://bucket.s3.test:9000/k/x");
  EXPECT_TRUE(
      sent[2].starts_with("GET http://bucket.s3.test:9000/?list-type=2"))
      << sent[2];
}

TEST_F(S3StoreTest, PathStyleEncodesTheKeyAsItIs) {
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  options_.http = scripted;
  Open();
  for (const std::string key : {"a/../b", "a//b", "/lead", "x%y+z", ".."}) {
    ASSERT_OK(store_->Put(key, key));
    EXPECT_EQ(GetOrDie(key), key);
  }
  const auto sent = scripted->sent();
  EXPECT_EQ(sent[0], "PUT http://s3.test:9000/bucket/a/../b");
  EXPECT_EQ(sent[6], "PUT http://s3.test:9000/bucket/x%25y%2Bz");
  EXPECT_EQ(fake_->Objects(kBucket).size(), 5u);
}

TEST_F(S3StoreTest, ListingTakesOneRequestPerPage) {
  hooks_.list_page_size = 3;
  Open();
  std::vector<ObjectInfo> want;
  for (int i = 0; i < 10; ++i) {
    const std::string key = "p/" + std::to_string(i);
    ASSERT_OK(store_->Put(key, std::string(i, 'x')));
    want.push_back({key, static_cast<uint64_t>(i)});
  }
  ASSERT_OK(store_->Put("q", "other"));
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("p/", "", &list));
  EXPECT_EQ(list, want);
  EXPECT_EQ(fake_->Count("ListObjectsV2"), 4);  // 3 + 3 + 3 + 1
  ASSERT_OK(store_->List("p/", "p/4", &list));
  EXPECT_EQ(list, std::vector<ObjectInfo>(want.begin() + 5, want.end()));
  ASSERT_OK(store_->List("", "p/8", &list));
  EXPECT_EQ(list, (std::vector<ObjectInfo>{{"p/9", 9}, {"q", 5}}));
}

// ---------------------------------------------------------------- multipart

TEST_F(S3StoreTest, LargeObjectIsAMultipartUpload) {
  Open();
  Random rnd(3);
  const std::string data = test::RandomString(&rnd, kPart * 5 / 2);
  std::unique_ptr<ObjectWriter> writer;
  ASSERT_OK(store_->NewWriter("big", WriteMode::kIfAbsent, &writer));
  for (size_t i = 0; i < data.size(); i += 100) {
    ASSERT_OK(writer->Append(std::string_view(data).substr(i, 100)));
  }
  EXPECT_LE(fake_->Count("UploadPart"), 2);  // the last part waits for Close
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
  ASSERT_OK(writer->Close());
  EXPECT_EQ(fake_->Count("CreateMultipartUpload"), 1);
  EXPECT_EQ(fake_->Count("UploadPart"), 3);
  EXPECT_EQ(fake_->Count("CompleteMultipartUpload"), 1);
  EXPECT_EQ(fake_->Count("PutObject"), 0);
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  EXPECT_EQ(GetOrDie("big"), data);
}

TEST_F(S3StoreTest, ObjectOfExactlyOnePartIsOnePut) {
  Open();
  ASSERT_OK(store_->Put("one", std::string(kPart, 'p')));
  EXPECT_EQ(fake_->Count("PutObject"), 1);
  EXPECT_EQ(fake_->Count("CreateMultipartUpload"), 0);
  // A part, then nothing more: the last part is the whole of the rest.
  ASSERT_OK(store_->Put("two", std::string(2 * kPart, 'p')));
  EXPECT_EQ(fake_->Count("UploadPart"), 2);
  EXPECT_EQ(GetOrDie("two"), std::string(2 * kPart, 'p'));
}

TEST_F(S3StoreTest, MultipartIfAbsentRefusesATakenKeyAndAborts) {
  Open();
  ASSERT_OK(store_->Put("k", "first"));
  EXPECT_ALREADY_EXISTS(
      store_->Put("k", std::string(3 * kPart, 'x'), WriteMode::kIfAbsent));
  EXPECT_EQ(fake_->Count("AbortMultipartUpload"), 1);
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  EXPECT_EQ(GetOrDie("k"), "first");
  // kOverwrite replaces it.
  ASSERT_OK(store_->Put("k", std::string(3 * kPart, 'y')));
  EXPECT_EQ(GetOrDie("k"), std::string(3 * kPart, 'y'));
}

TEST_F(S3StoreTest, AbandonedMultipartWriterAbortsItsUpload) {
  Open();
  {
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
    ASSERT_OK(writer->Append(std::string(2 * kPart, 'x')));
    EXPECT_EQ(fake_->OpenUploads(), 1u);
  }
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
}

TEST_F(S3StoreTest, FailedPartFailsTheWriterAndAbortsTheUpload) {
  options_.max_attempts = 2;
  for (const int parallelism : {1, 4}) {
    options_.upload_parallelism = parallelism;
    Open();
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
    fake_->SetFault([](const HttpRequest& r, int) {
      return r.url.find("partNumber=2&") != std::string::npos
                 ? HttpFault::kRefuse
                 : HttpFault::kNone;
    });
    Status s = writer->Append(std::string(3 * kPart, 'x'));
    if (parallelism == 1) {
      EXPECT_IO_ERROR(s);
    } else {
      // The threads fail the writer at the latest when it needs room for
      // another part.
      for (int i = 0; i < 10 && s.ok(); ++i) {
        s = writer->Append(std::string(kPart, 'x'));
      }
      EXPECT_IO_ERROR(s);
    }
    EXPECT_NE(s.message().find("after 2 attempts"), std::string::npos)
        << s.to_string();
    EXPECT_IO_ERROR(writer->Append("more"));
    EXPECT_IO_ERROR(writer->Close());
    EXPECT_EQ(fake_->Count("CompleteMultipartUpload"), 0);
    EXPECT_EQ(fake_->OpenUploads(), 0u);
    EXPECT_TRUE(fake_->Objects(kBucket).empty());
  }
}

// Passes requests on, but holds each part of an upload until `together` of
// them wait (or a time limit passes), and then lets the last one go first.
class PartGate final : public HttpClient {
 public:
  PartGate(std::shared_ptr<HttpClient> next, int together)
      : next_(std::move(next)), together_(together) {}

  Status Send(const HttpRequest& request, HttpResponse* response) override {
    if (request.url.find("partNumber=") == std::string::npos) {
      return next_->Send(request, response);
    }
    {
      std::unique_lock<std::mutex> l(mu_);
      const int turn = waiting_++;
      most_ = std::max(most_, waiting_);
      threads_.insert(std::this_thread::get_id());
      cv_.notify_all();
      const auto limit = std::chrono::seconds(10);
      full_ = cv_.wait_for(l, limit, [&] {
        return waiting_ >= together_ || leaving_;
      }) && full_;
      leaving_ = true;
      cv_.wait_for(l, limit, [&] { return waiting_ == turn + 1; });
    }
    Status s = next_->Send(request, response);
    std::lock_guard<std::mutex> l(mu_);
    if (--waiting_ == 0) {
      leaving_ = false;
    }
    cv_.notify_all();
    return s;
  }

  // Whether every group of parts was complete within the limit.
  bool full() const {
    std::lock_guard<std::mutex> l(mu_);
    return full_;
  }
  int most() const {
    std::lock_guard<std::mutex> l(mu_);
    return most_;
  }
  std::set<std::thread::id> threads() const {
    std::lock_guard<std::mutex> l(mu_);
    return threads_;
  }

 private:
  const std::shared_ptr<HttpClient> next_;
  const int together_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  int waiting_ = 0;
  int most_ = 0;
  bool leaving_ = false;
  bool full_ = true;
  std::set<std::thread::id> threads_;
};

TEST_F(S3StoreTest, PartsAreUploadedInParallel) {
  constexpr int kParallelism = 3;
  auto gate = std::make_shared<PartGate>(fake_, kParallelism);
  options_.http = gate;
  options_.upload_parallelism = kParallelism;
  Open();
  Random rnd(5);
  const std::string data = test::RandomString(&rnd, kPart * kParallelism);
  ASSERT_OK(store_->Put("k", data));
  EXPECT_TRUE(gate->full());  // each part waited for the two others
  EXPECT_EQ(gate->most(), kParallelism);
  EXPECT_EQ(GetOrDie("k"), data);  // in order, though the last came first
  EXPECT_EQ(fake_->OpenUploads(), 0u);
}

TEST_F(S3StoreTest, NoMorePartsAtATimeThanAsked) {
  Random rnd(6);
  const std::string data = test::RandomString(&rnd, kPart * 20 + 5);
  for (const int parallelism : {1, 2, 5}) {
    auto gate = std::make_shared<PartGate>(fake_, 1);
    options_.http = gate;
    options_.upload_parallelism = parallelism;
    Open();
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
    for (size_t i = 0; i < data.size(); i += 700) {
      ASSERT_OK(writer->Append(std::string_view(data).substr(i, 700)));
    }
    ASSERT_OK(writer->Close());
    EXPECT_LE(gate->most(), parallelism);
    EXPECT_LE(gate->threads().size(), static_cast<size_t>(parallelism));
    if (parallelism == 1) {
      EXPECT_EQ(gate->threads().count(std::this_thread::get_id()), 1u);
    }
    EXPECT_EQ(GetOrDie("k"), data);
  }
}

// A part that arrives after the upload was aborted could stay in the bucket.
TEST_F(S3StoreTest, UploadIsAbortedOnlyOnceNoPartIsUnderWay) {
  Open();
  fake_->SetFault([](const HttpRequest& r, int) {
    if (r.url.find("partNumber=") != std::string::npos) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return HttpFault::kNone;
  });
  {
    std::unique_ptr<ObjectWriter> writer;
    ASSERT_OK(store_->NewWriter("k", WriteMode::kOverwrite, &writer));
    ASSERT_OK(writer->Append(std::string(4 * kPart, 'x')));
  }
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  const std::vector<std::string> log = fake_->Log();
  ASSERT_FALSE(log.empty());
  EXPECT_EQ(log.back(), "AbortMultipartUpload k");
}

TEST_F(S3StoreTest, FailedPartCancelsTheRetriesOfTheOthers) {
  options_.max_attempts = kMaxS3Attempts;
  options_.upload_parallelism = 2;
  hooks_.sleep = [](int) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  };
  Open();
  auto others = std::make_shared<std::atomic<int>>(0);
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  HttpResponse denied;
  denied.status = 403;
  denied.body = "<Error><Code>AccessDenied</Code></Error>";
  scripted->Answer("partNumber=2&", denied);
  options_.http = scripted;
  Open();
  // Part 1 is throttled for ever; part 2 is refused for good.
  fake_->SetFault([others](const HttpRequest& r, int) {
    if (r.url.find("partNumber=1&") != std::string::npos) {
      others->fetch_add(1);
      return HttpFault::kSlowDown;
    }
    return HttpFault::kNone;
  });
  const Status s = store_->Put("k", std::string(3 * kPart, 'x'));
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("AccessDenied"), std::string::npos)
      << s.to_string();
  EXPECT_LT(others->load(), kMaxS3Attempts);
  EXPECT_EQ(fake_->OpenUploads(), 0u);
}

// ---------------------------------------------------------- DeleteObjects

TEST_F(S3StoreTest, DeleteManyIsOneRequestPerBatch) {
  hooks_.delete_batch_size = 3;
  Open();
  const auto keys = [&](int n) {
    std::vector<std::string> result;
    for (int i = 0; i < n; ++i) {
      result.push_back("k" + std::to_string(i));
      EXPECT_OK(store_->Put(result.back(), "v"));
    }
    fake_->ResetCounts();
    return result;
  };
  std::vector<std::string> failed;
  ASSERT_OK(store_->DeleteMany(keys(8), &failed));  // 3, 3 and 2
  EXPECT_EQ(fake_->Count("DeleteObjects"), 3);
  EXPECT_EQ(fake_->Count(), 3);
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
  ASSERT_OK(store_->DeleteMany(keys(7), &failed));  // 3, 3 and a DELETE
  EXPECT_EQ(fake_->Count("DeleteObjects"), 2);
  EXPECT_EQ(fake_->Count("DeleteObject"), 1);
  ASSERT_OK(store_->DeleteMany(keys(3), &failed));
  EXPECT_EQ(fake_->Count(), 1);
  fake_->ResetCounts();
  ASSERT_OK(store_->DeleteMany({}, &failed));
  EXPECT_EQ(fake_->Count(), 0);
  EXPECT_TRUE(failed.empty());

  // S3 takes 1000 keys, which is the default.
  hooks_.delete_batch_size = s3::StoreHooks().delete_batch_size;
  Open();
  ASSERT_OK(store_->DeleteMany(keys(1002), &failed));
  EXPECT_EQ(fake_->Count("DeleteObjects"), 2);
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
}

TEST_F(S3StoreTest, DeleteManyTriesAgainOnlyWhatFailed) {
  options_.max_attempts = 4;
  Open();
  const std::vector<std::string> keys = {"a", "b", "c", "d", "e"};
  const auto put_all = [&] {
    for (const std::string& key : keys) {
      EXPECT_OK(store_->Put(key, "v"));
    }
    fake_->ResetCounts();
  };
  std::vector<std::string> failed;
  put_all();
  fake_->RefuseDeletion("b", "SlowDown", 2);
  fake_->RefuseDeletion("c", "InternalError", 2);
  fake_->RefuseDeletion("d", "NoSuchKey", 1);  // is deleted already
  ASSERT_OK(store_->DeleteMany(keys, &failed));
  EXPECT_TRUE(failed.empty());
  EXPECT_EQ(fake_->Count("DeleteObjects"), 3);
  EXPECT_EQ(Sleeps().size(), 2u);
  EXPECT_EQ(fake_->Objects(kBucket).size(), 1u);  // d, by the fake's lie

  // An error that S3 does not ask to retry fails its object only.
  put_all();
  fake_->RefuseDeletion("b", "AccessDenied", 100);
  Status s = store_->DeleteMany(keys, &failed);
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("DELETE b: AccessDenied: injected"),
            std::string::npos)
      << s.to_string();
  EXPECT_EQ(failed, std::vector<std::string>{"b"});
  EXPECT_EQ(fake_->Count("DeleteObjects"), 1);
  EXPECT_EQ(fake_->Objects(kBucket).size(), 1u);

  // The attempts run out.
  put_all();
  fake_->RefuseDeletion("b", "SlowDown", 100);
  fake_->RefuseDeletion("e", "SlowDown", 100);
  EXPECT_IO_ERROR(store_->DeleteMany(keys, &failed));
  EXPECT_EQ(failed, (std::vector<std::string>{"b", "e"}));
  EXPECT_EQ(fake_->Count("DeleteObjects"), 4);
  EXPECT_IO_ERROR(store_->DeleteMany(keys, nullptr));
}

TEST_F(S3StoreTest, DeleteManyWhoseRequestFails) {
  options_.max_attempts = 3;
  Open();
  const std::vector<std::string> keys = {"a", "b"};
  std::vector<std::string> failed;
  ASSERT_OK(store_->Put("a", "v"));
  ASSERT_OK(store_->Put("b", "v"));
  // Each of these is tried again, a lost answer too.
  for (const HttpFault fault :
       {HttpFault::kRefuse, HttpFault::kServerError, HttpFault::kSlowDown,
        HttpFault::kErrorIn200, HttpFault::kLoseAnswer}) {
    FailRequests({0, 1}, fault);
    ASSERT_OK(store_->DeleteMany(keys, &failed));
    fake_->SetFault(nullptr);
    EXPECT_TRUE(fake_->Objects(kBucket).empty());
    ASSERT_OK(store_->Put("a", "v"));
    ASSERT_OK(store_->Put("b", "v"));
  }
  FailRequests({0, 1, 2}, HttpFault::kRefuse);
  EXPECT_IO_ERROR(store_->DeleteMany(keys, &failed));
  EXPECT_EQ(failed, keys);
  fake_->SetFault(nullptr);
  EXPECT_EQ(fake_->Objects(kBucket).size(), 2u);
}

TEST_F(S3StoreTest, ServiceWithoutDeleteObjectsDeletesOneByOne) {
  FakeS3::Options fake_options;
  fake_options.has_delete_objects = false;
  auto fake = std::make_shared<FakeS3>(fake_options);
  fake->CreateBucket(kBucket);
  auto scripted = std::make_shared<ScriptedHttp>(fake);
  options_.http = scripted;
  for (const bool answers_405 : {false, true}) {
    if (answers_405) {
      HttpResponse refusal;
      refusal.status = 405;
      scripted->Answer("?delete", refusal);
    }
    Open();  // a store that does not know yet
    fake->ResetCounts();
    for (int round = 0; round < 2; ++round) {
      ASSERT_OK(store_->Put("a", "v"));
      ASSERT_OK(store_->Put("b", "v"));
      std::vector<std::string> failed;
      ASSERT_OK(store_->DeleteMany({"a", "b"}, &failed));
      EXPECT_TRUE(failed.empty());
      EXPECT_TRUE(fake->Objects(kBucket).empty());
    }
    EXPECT_EQ(fake->Count("DeleteObject"), 4);
    EXPECT_EQ(fake->Count("DeleteObjects"), answers_405 ? 0 : 1);
  }
}

// -------------------------------------------------------- unsigned bodies

TEST_F(S3StoreTest, BodiesAreSignedUnlessToldOtherwise) {
  options_.endpoint = "https://s3.test";
  for (const bool sign : {true, false}) {
    options_.sign_payload = sign;
    Open();
    fake_->ResetCounts();
    ASSERT_OK(store_->Put("small", "data"));
    ASSERT_OK(store_->Put("empty", ""));  // its hash costs nothing
    ASSERT_OK(store_->Put("large", std::string(kPart * 5 / 2, 'x')));
    EXPECT_EQ(GetOrDie("small"), "data");
    EXPECT_EQ(GetOrDie("large"), std::string(kPart * 5 / 2, 'x'));
    ASSERT_OK(store_->DeleteMany({"small", "large", "empty"}, nullptr));
    EXPECT_TRUE(fake_->Objects(kBucket).empty());
    // small, three parts, the completion and the deletion.
    EXPECT_EQ(fake_->SignedBodies(), sign ? 6 : 0);
    EXPECT_EQ(fake_->UnsignedBodies(), sign ? 0 : 6);
  }
}

// Changes the body of every PUT, as a fault on the way would.
class DamagingHttp final : public HttpClient {
 public:
  explicit DamagingHttp(std::shared_ptr<HttpClient> next)
      : next_(std::move(next)) {}
  Status Send(const HttpRequest& request, HttpResponse* response) override {
    HttpRequest changed = request;
    std::string body(request.body);
    if (request.method == "PUT" && !body.empty()) {
      body[0] ^= 1;
      changed.body = body;
    }
    return next_->Send(changed, response);
  }

 private:
  const std::shared_ptr<HttpClient> next_;
};

TEST_F(S3StoreTest, OnlyASignedBodyIsCheckedByTheService) {
  options_.endpoint = "https://s3.test";
  options_.http = std::make_shared<DamagingHttp>(fake_);
  Open();
  const Status s = store_->Put("k", "data");
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("XAmzContentSHA256Mismatch"), std::string::npos)
      << s.to_string();
  options_.sign_payload = false;
  Open();
  ASSERT_OK(store_->Put("k", "data"));
  EXPECT_EQ(GetOrDie("k"), "eata");
}

TEST_F(S3StoreTest, CompleteWithAnErrorIn200IsRetried) {
  Open();
  auto errors = std::make_shared<std::atomic<int>>(0);
  fake_->SetFault([errors](const HttpRequest& r, int) {
    return r.method == "POST" && r.url.find("uploadId=") != std::string::npos &&
                   errors->fetch_add(1) == 0
               ? HttpFault::kErrorIn200
               : HttpFault::kNone;
  });
  ASSERT_OK(store_->Put("k", std::string(2 * kPart + 1, 'z')));
  EXPECT_EQ(fake_->Count("CompleteMultipartUpload"), 1);
  EXPECT_EQ(Sleeps().size(), 1u);
  EXPECT_EQ(GetOrDie("k"), std::string(2 * kPart + 1, 'z'));
}

TEST_F(S3StoreTest, CompleteWhoseAnswerIsLostIsAnIOErrorOrDone) {
  Open();
  // The retry finds no upload: the object may be there or not.
  bool lost = false;
  fake_->SetFault([&lost](const HttpRequest& r, int) {
    if (r.method == "POST" && r.url.find("uploadId=") != std::string::npos &&
        !lost) {
      lost = true;
      return HttpFault::kLoseAnswer;
    }
    return HttpFault::kNone;
  });
  EXPECT_IO_ERROR(store_->Put("k", std::string(2 * kPart + 1, 'z')));
  EXPECT_EQ(GetOrDie("k"), std::string(2 * kPart + 1, 'z'));
}

// ------------------------------------------------------------------ retries

TEST_F(S3StoreTest, TransientFailuresAreRetriedWithGrowingWaits) {
  options_.initial_backoff_ms = 10;
  options_.max_backoff_ms = 50;
  Open();
  for (const HttpFault fault :
       {HttpFault::kRefuse, HttpFault::kServerError, HttpFault::kSlowDown}) {
    FailRequests({0, 1, 2, 3, 4}, fault);
    sleeps_.clear();
    ASSERT_OK(store_->Put("k", "v"));
    const auto sleeps = Sleeps();
    ASSERT_EQ(sleeps.size(), 5u);
    const int limits[] = {10, 20, 40, 50, 50};
    for (size_t i = 0; i < sleeps.size(); ++i) {
      EXPECT_GE(sleeps[i], 0);
      EXPECT_LE(sleeps[i], limits[i]) << i;
    }
  }
  EXPECT_EQ(fake_->Count("PutObject"), 3);
  fake_->SetFault(nullptr);
}

TEST_F(S3StoreTest, AttemptsRunOutWithAnIOError) {
  options_.max_attempts = 3;
  Open();
  fake_->SetFault(
      [](const HttpRequest&, int) { return HttpFault::kServerError; });
  const Status s = store_->Put("k", "v");
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("500 InternalError"), std::string::npos)
      << s.to_string();
  EXPECT_NE(s.message().find("after 3 attempts"), std::string::npos);
  EXPECT_EQ(Sleeps().size(), 2u);
  std::string data;
  EXPECT_IO_ERROR(store_->Get("k", &data));
  uint64_t size;
  EXPECT_IO_ERROR(store_->GetSize("k", &size));
  std::vector<ObjectInfo> list;
  EXPECT_IO_ERROR(store_->List("", "", &list));
  EXPECT_IO_ERROR(store_->Delete("k"));
}

TEST_F(S3StoreTest, IfAbsentPutWhoseAnswerIsLostIsAlreadyExistsOnRetry) {
  Open();
  FailRequests({0}, HttpFault::kLoseAnswer);
  // The first attempt wrote the object; the retry finds it. The contract
  // allows AlreadyExists here, and a caller that reads back finds its own.
  EXPECT_ALREADY_EXISTS(store_->Put("k", "mine", WriteMode::kIfAbsent));
  EXPECT_EQ(GetOrDie("k"), "mine");
  EXPECT_EQ(fake_->Count("PutObject"), 2);
}

TEST_F(S3StoreTest, LostAnswersOfOtherRequestsAreHarmless) {
  Open();
  ASSERT_OK(store_->Put("k", "v"));
  FailRequests({0}, HttpFault::kLoseAnswer);
  ASSERT_OK(store_->Delete("k"));  // the retry finds nothing: still OK
  FailRequests({0}, HttpFault::kLoseAnswer);
  ASSERT_OK(store_->Put("k", "w"));  // kOverwrite: the retry replaces
  FailRequests({0, 1}, HttpFault::kLoseAnswer);
  EXPECT_EQ(GetOrDie("k"), "w");
}

TEST_F(S3StoreTest, AClockThatIsOffIsCorrected) {
  FakeS3::Options fake_options;
  fake_options.min_part_size = kPart;
  fake_options.now = [] { return int64_t{2000000000}; };
  fake_ = std::make_shared<FakeS3>(fake_options);
  fake_->CreateBucket(kBucket);
  options_.http = fake_;
  hooks_.now = [] { return int64_t{2000000000 - 3600}; };  // an hour late
  Open();
  ASSERT_OK(store_->Put("k", "v"));
  EXPECT_EQ(Sleeps().size(), 1u);
  ASSERT_OK(store_->Put("k", "w"));
  EXPECT_EQ(Sleeps().size(), 1u);  // corrected once for all
  EXPECT_EQ(GetOrDie("k"), "w");
}

TEST_F(S3StoreTest, CredentialsComeFromTheProviderForEachRequest) {
  std::atomic<int> calls{0};
  options_.credentials = {};
  options_.credentials_provider = [&calls](S3Credentials* c) {
    ++calls;
    *c = {"AKIDFAKE", "fake/secret+key", "session"};
    return Status::OK();
  };
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  options_.http = scripted;
  Open();
  ASSERT_OK(store_->Put("k", "v"));
  EXPECT_EQ(GetOrDie("k"), "v");
  EXPECT_EQ(calls.load(), 2);
  options_.credentials_provider = [](S3Credentials*) {
    return Status::IOError("expired");
  };
  Open();
  const Status s = store_->Put("k", "v");
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("expired"), std::string::npos);
}

// ------------------------------------------------------------------- errors

TEST_F(S3StoreTest, ErrorAnswersMapToStatuses) {
  options_.credentials.secret_access_key = "wrong";
  Open();
  Status s = store_->Put("k", "v");
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("403 SignatureDoesNotMatch"), std::string::npos)
      << s.to_string();
  options_.credentials = {"OTHER", "fake/secret+key", ""};
  Open();
  EXPECT_IO_ERROR(store_->Put("k", "v"));
  options_.credentials = {"AKIDFAKE", "fake/secret+key", ""};
  options_.bucket = "missing";
  Open();
  std::string data;
  s = store_->Get("k", &data);
  EXPECT_IO_ERROR(s);  // a missing bucket is no missing object
  EXPECT_NE(s.message().find("NoSuchBucket"), std::string::npos);
  std::vector<ObjectInfo> list;
  EXPECT_IO_ERROR(store_->List("", "", &list));
  EXPECT_IO_ERROR(store_->Delete("k"));
  s = store_->Put("big", std::string(2 * kPart, 'b'));  // no upload begins
  EXPECT_NE(s.message().find("NoSuchBucket"), std::string::npos);
  // A part the service refuses fails the writer.
  options_.bucket = kBucket;
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  HttpResponse denied;
  denied.status = 403;
  denied.body = "<Error><Code>AccessDenied</Code></Error>";
  scripted->Answer("partNumber", denied);
  options_.http = scripted;
  Open();
  s = store_->Put("big", std::string(2 * kPart, 'b'));
  EXPECT_NE(s.message().find("403 AccessDenied"), std::string::npos)
      << s.to_string();
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  EXPECT_TRUE(Sleeps().empty());  // none of these is retried
}

TEST_F(S3StoreTest, AnObjectOfMoreThan10000PartsIsRefused) {
  hooks_.min_part_size = 1;
  options_.part_size = 1;
  Open();
  const Status s = store_->Put("k", std::string(10001, 'x'));
  EXPECT_IO_ERROR(s);
  EXPECT_NE(s.message().find("more than 10000 parts"), std::string::npos)
      << s.to_string();
  // Those that were queued when the writer gave up are not uploaded.
  EXPECT_LE(fake_->Count("UploadPart"), 10000);
  EXPECT_GE(fake_->Count("UploadPart"), 10000 - options_.upload_parallelism);
  EXPECT_EQ(fake_->OpenUploads(), 0u);
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
}

TEST_F(S3StoreTest, NotImplementedIsNotSupported) {
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  HttpResponse answer;
  answer.status = 501;
  answer.body = "<Error><Code>NotImplemented</Code></Error>";
  scripted->Answer("PUT", answer);
  options_.http = scripted;
  Open();
  EXPECT_NOT_SUPPORTED(store_->Put("k", "v", WriteMode::kIfAbsent));
}

TEST_F(S3StoreTest, AServiceThatIgnoresTheRangeStillGivesTheRange) {
  FakeS3::Options fake_options;
  fake_options.honour_range = false;
  fake_ = std::make_shared<FakeS3>(fake_options);
  fake_->CreateBucket(kBucket);
  options_.http = fake_;
  Open();
  ASSERT_OK(store_->Put("k", "0123456789"));
  std::string data;
  ASSERT_OK(store_->GetRange("k", 3, 4, &data));
  EXPECT_EQ(data, "3456");
  ASSERT_OK(store_->GetRange("k", 8, 100, &data));
  EXPECT_EQ(data, "89");
  ASSERT_OK(store_->GetRange("k", 10, 1, &data));
  EXPECT_EQ(data, "");
}

TEST_F(S3StoreTest, AnswersItCannotTrustAreIOErrors) {
  auto scripted = std::make_shared<ScriptedHttp>(fake_);
  options_.http = scripted;
  Open();
  ASSERT_OK(store_->Put("k", "0123456789"));
  const auto expect = [&](const char* match, int status, std::string body,
                          std::vector<HttpHeader> headers,
                          const std::function<Status()>& call,
                          const char* what) {
    HttpResponse answer;
    answer.status = status;
    answer.body = std::move(body);
    answer.headers = std::move(headers);
    scripted->Answer(match, answer);
    const Status s = call();
    EXPECT_IO_ERROR(s) << what;
    EXPECT_NE(s.message().find(what), std::string::npos) << s.to_string();
    scripted->Answer("", HttpResponse());
  };
  std::string data;
  uint64_t size;
  std::vector<ObjectInfo> list;
  expect(
      "GET", 206, "0123", {},
      [&] { return store_->GetRange("k", 0, 2, &data); },
      "4 bytes for a range of 2");
  expect(
      "HEAD", 200, "", {}, [&] { return store_->GetSize("k", &size); },
      "no Content-Length");
  expect(
      "HEAD", 200, "", {{"Content-Length", "12x"}},
      [&] { return store_->GetSize("k", &size); }, "no Content-Length");
  for (const char* length :
       {"", "18446744073709551616", "123456789012345678901"}) {
    expect(
        "HEAD", 200, "", {{"Content-Length", length}},
        [&] { return store_->GetSize("k", &size); }, "no Content-Length");
  }
  expect(
      "list-type", 200, "<ListBucketResult><Contents>", {},
      [&] { return store_->List("", "", &list); }, "XML");
  expect(
      "list-type", 200,
      "<ListBucketResult><Contents><Key>b</Key><Size>1</Size></Contents>"
      "<Contents><Key>a</Key><Size>1</Size></Contents></ListBucketResult>",
      {}, [&] { return store_->List("", "", &list); }, "out of order");
  expect(
      "list-type", 200,
      "<ListBucketResult><Contents><Key>x</Key><Size>1</Size></Contents>"
      "</ListBucketResult>",
      {}, [&] { return store_->List("p", "", &list); }, "out of order");
  expect(
      "list-type", 200,
      "<ListBucketResult><Contents><Key>a</Key><Size>1</Size></Contents>"
      "</ListBucketResult>",
      {}, [&] { return store_->List("", "a", &list); }, "out of order");
  expect(
      "list-type", 200,
      "<ListBucketResult><IsTruncated>true</IsTruncated>"
      "<NextContinuationToken>t</NextContinuationToken></ListBucketResult>",
      {}, [&] { return store_->List("", "", &list); }, "does not advance");
  expect(
      "uploads", 200, "<Nothing/>", {},
      [&] { return store_->Put("big", std::string(2 * kPart, 'b')); },
      "UploadId");
  expect(
      "partNumber", 200, "", {},
      [&] { return store_->Put("big", std::string(2 * kPart, 'b')); },
      "no ETag");
  std::vector<std::string> failed;
  for (const auto& [body, what] :
       std::vector<std::pair<std::string, const char*>>{
           {"", "XML"},
           {"<Nothing/>", "<Nothing>"},
           {"<DeleteResult><Error><Key>x</Key></Error></DeleteResult>",
            "not asked for"}}) {
    failed.clear();
    expect(
        "?delete", 200, body, {},
        [&] {
          return store_->DeleteMany({"k", "l"}, &failed);
        },
        what);
    EXPECT_EQ(failed, (std::vector<std::string>{"k", "l"}));
  }
  EXPECT_TRUE(list.empty());
  EXPECT_EQ(size, 0u);
  EXPECT_EQ(data, "");
}

// --------------------------------------------------- conditional writes

TEST(CheckConditionalWritesTest, StoresThatKeepTheRule) {
  auto mem = NewMemObjectStore();
  EXPECT_OK(CheckConditionalWrites(*mem, "probe"));
  std::vector<ObjectInfo> list;
  ASSERT_OK(mem->List("", "", &list));
  EXPECT_TRUE(list.empty());

  ASSERT_OK(mem->Put("taken", "x"));
  EXPECT_INVALID_ARGUMENT(CheckConditionalWrites(*mem, "taken"));
  std::string data;
  ASSERT_OK(mem->Get("taken", &data));
  EXPECT_EQ(data, "x");
  EXPECT_INVALID_ARGUMENT(CheckConditionalWrites(*mem, ""));

  auto fake = std::make_shared<FakeS3>();
  fake->CreateBucket(kBucket);
  S3Options options;
  options.endpoint = "http://s3.test";
  options.bucket = kBucket;
  options.credentials = {"AKIDFAKE", "fake/secret+key", ""};
  options.http = fake;
  options.part_size = kMinS3PartSize;
  std::unique_ptr<ObjectStore> s3;
  ASSERT_OK(NewS3ObjectStore(options, &s3));
  EXPECT_OK(CheckConditionalWrites(*s3, "probe"));
  EXPECT_TRUE(fake->Objects(kBucket).empty());

  // The answer of the first write is lost; its retry finds the object.
  options.max_attempts = 2;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 1;
  ASSERT_OK(NewS3ObjectStore(options, &s3));
  fake->SetFault([](const HttpRequest&, int i) {
    return i == 0 ? HttpFault::kLoseAnswer : HttpFault::kNone;
  });
  EXPECT_OK(CheckConditionalWrites(*s3, "probe"));
  EXPECT_TRUE(fake->Objects(kBucket).empty());
  // A check that could not delete its object leaves it to the next one.
  fake->SetFault([](const HttpRequest& r, int) {
    return r.method == "DELETE" ? HttpFault::kRefuse : HttpFault::kNone;
  });
  EXPECT_IO_ERROR(CheckConditionalWrites(*s3, "probe"));
  EXPECT_EQ(fake->Objects(kBucket).size(), 1u);
  fake->SetFault(nullptr);
  EXPECT_OK(CheckConditionalWrites(*s3, "probe"));
  EXPECT_TRUE(fake->Objects(kBucket).empty());
}

TEST(CheckConditionalWritesTest, AServiceThatIgnoresTheRuleIsNotSupported) {
  FakeS3::Options fake_options;
  fake_options.honour_if_none_match = false;
  auto fake = std::make_shared<FakeS3>(fake_options);
  fake->CreateBucket(kBucket);
  S3Options options;
  options.endpoint = "http://s3.test";
  options.bucket = kBucket;
  options.credentials = {"AKIDFAKE", "fake/secret+key", ""};
  options.http = fake;
  options.part_size = kMinS3PartSize;
  std::unique_ptr<ObjectStore> s3;
  ASSERT_OK(NewS3ObjectStore(options, &s3));
  const Status s = CheckConditionalWrites(*s3, "probe");
  EXPECT_NOT_SUPPORTED(s);
  EXPECT_NE(s.message().find("ignores conditional writes"), std::string::npos);
  EXPECT_TRUE(fake->Objects(kBucket).empty());
}

// ------------------------------------------------------- libcurl over TCP

#if defined(LSM_TEST_WITH_CURL)

class CurlS3Test : public ::testing::Test {
 protected:
  CurlS3Test()
      : fake_(std::make_shared<FakeS3>()),
        server_([this](const HttpRequest& r) { return fake_->Handle(r); }) {}

  void SetUp() override {
    fake_->CreateBucket(kBucket);
    ASSERT_OK(server_.Start());
    // The default timeouts: under valgrind the server takes seconds to check
    // the hash of a part, and no byte moves meanwhile.
    std::unique_ptr<HttpClient> http;
    ASSERT_OK(NewCurlHttpClient(CurlHttpOptions(), &http));
    options_.endpoint = server_.endpoint();
    options_.bucket = kBucket;
    options_.credentials = {"AKIDFAKE", "fake/secret+key", ""};
    options_.http = std::move(http);
    options_.part_size = kMinS3PartSize;
    options_.initial_backoff_ms = 1;
    options_.max_backoff_ms = 1;
    ASSERT_OK(NewS3ObjectStore(options_, &store_));
  }

  std::shared_ptr<FakeS3> fake_;
  test::HttpTestServer server_;
  S3Options options_;
  std::unique_ptr<ObjectStore> store_;
};

TEST_F(CurlS3Test, EveryCallOverHttp) {
  ASSERT_TRUE(CurlHttpClientAvailable());
  Random rnd(9);
  const std::string big = test::RandomString(&rnd, kMinS3PartSize * 2 + 77);
  ASSERT_OK(store_->Put("dir/big", big, WriteMode::kIfAbsent));
  EXPECT_EQ(fake_->Count("UploadPart"), 3);
  ASSERT_OK(store_->Put("dir/a b+c", ""));
  ASSERT_OK(store_->Put("dir/..", "dots"));
  EXPECT_ALREADY_EXISTS(store_->Put("dir/..", "again", WriteMode::kIfAbsent));
  std::string data;
  ASSERT_OK(store_->Get("dir/big", &data));
  EXPECT_EQ(data, big);
  ASSERT_OK(store_->GetRange("dir/big", 100, 1000, &data));
  EXPECT_EQ(data, big.substr(100, 1000));
  ASSERT_OK(store_->GetRange("dir/a b+c", 0, 10, &data));
  EXPECT_EQ(data, "");
  ASSERT_OK(store_->Get("dir/..", &data));
  EXPECT_EQ(data, "dots");
  uint64_t size = 0;
  ASSERT_OK(store_->GetSize("dir/big", &size));
  EXPECT_EQ(size, big.size());
  EXPECT_NOT_FOUND(store_->GetSize("dir/missing", &size));
  EXPECT_NOT_FOUND(store_->Get("dir/missing", &data));
  std::vector<ObjectInfo> list;
  ASSERT_OK(store_->List("dir/", "", &list));
  EXPECT_EQ(list,
            (std::vector<ObjectInfo>{
                {"dir/..", 4}, {"dir/a b+c", 0}, {"dir/big", big.size()}}));
  ASSERT_OK(store_->Delete("dir/big"));
  ASSERT_OK(store_->Delete("dir/big"));
  EXPECT_NOT_FOUND(store_->Get("dir/big", &data));
  ASSERT_OK(store_->DeleteMany({"dir/a b+c", "dir/.."}, nullptr));
  EXPECT_EQ(fake_->Count("DeleteObjects"), 1);
  EXPECT_TRUE(fake_->Objects(kBucket).empty());
  // Connections are kept alive: one for each part that was under way.
  EXPECT_LE(server_.connections(), 4);
}

TEST_F(CurlS3Test, BrokenConnectionsAreRetried) {
  using Fault = test::HttpTestServer::Fault;
  for (const Fault fault :
       {Fault::kCloseUnread, Fault::kCloseUnanswered, Fault::kCloseInTheBody}) {
    ASSERT_OK(store_->Put("k", "value"));
    server_.SetFault([fault](int i) { return i == 0 ? fault : Fault::kNone; });
    std::string data;
    ASSERT_OK(store_->Get("k", &data));
    EXPECT_EQ(data, "value");
  }
  // A lost answer of a conditional write.
  server_.SetFault(
      [](int i) { return i == 0 ? Fault::kCloseUnanswered : Fault::kNone; });
  EXPECT_ALREADY_EXISTS(store_->Put("new", "mine", WriteMode::kIfAbsent));
  std::string data;
  ASSERT_OK(store_->Get("new", &data));
  EXPECT_EQ(data, "mine");
}

TEST_F(CurlS3Test, ConcurrentRequests) {
  std::vector<std::thread> threads;
  std::atomic<int> failures{0};
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 20; ++i) {
        const std::string key =
            "t" + std::to_string(t) + "/" + std::to_string(i);
        std::string data;
        if (!store_->Put(key, key).ok() || !store_->Get(key, &data).ok() ||
            data != key) {
          ++failures;
        }
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(fake_->Objects(kBucket).size(), 160u);
}

TEST(CurlHttpClientTest, OptionsAreChecked) {
  std::unique_ptr<HttpClient> client;
  CurlHttpOptions options;
  options.connect_timeout_ms = 0;
  EXPECT_INVALID_ARGUMENT(NewCurlHttpClient(options, &client));
  options = CurlHttpOptions();
  options.max_idle_connections = 1025;
  EXPECT_INVALID_ARGUMENT(NewCurlHttpClient(options, &client));
  options = CurlHttpOptions();
  options.stall_timeout_ms = -1;
  EXPECT_INVALID_ARGUMENT(NewCurlHttpClient(options, &client));
  EXPECT_EQ(client, nullptr);
}

TEST(CurlHttpClientTest, EveryOptionReachesTheTransfer) {
  test::HttpTestServer server([](const HttpRequest& r) {
    HttpResponse answer;
    answer.status = 200;
    answer.headers = {{"X-Method", r.method}};
    answer.body = r.method + " " + r.url;
    return answer;
  });
  ASSERT_OK(server.Start());
  CurlHttpOptions options;
  options.request_timeout_ms = 10000;
  options.ca_file = "no-such-ca.pem";  // read for https only
  options.verify_tls = false;
  options.max_idle_connections = 0;
  std::unique_ptr<HttpClient> client;
  ASSERT_OK(NewCurlHttpClient(options, &client));
  for (const char* method : {"GET", "HEAD", "PUT", "POST", "DELETE"}) {
    HttpResponse response;
    ASSERT_OK(client->Send({method, server.endpoint() + "/p?q=1", {}, "body"},
                           &response));
    EXPECT_EQ(response.status, 200);
    ASSERT_NE(response.FindHeader("x-method"), nullptr);
    EXPECT_EQ(*response.FindHeader("x-method"), method);
    EXPECT_EQ(response.body,
              std::string(method) == "HEAD"
                  ? ""
                  : std::string(method) + " " + server.endpoint() + "/p?q=1");
  }
  // No connection is kept: each request opens one.
  EXPECT_EQ(server.connections(), 5);
}

TEST(CurlHttpClientTest, NoServerIsAnIOError) {
  test::HttpTestServer server(
      [](const HttpRequest&) { return HttpResponse(); });
  ASSERT_OK(server.Start());
  const std::string endpoint = server.endpoint();
  server.Stop();  // the port is free now
  std::unique_ptr<HttpClient> client;
  CurlHttpOptions options;
  options.connect_timeout_ms = 1000;
  ASSERT_OK(NewCurlHttpClient(options, &client));
  HttpResponse response;
  response.status = 7;
  const Status s = client->Send({"GET", endpoint + "/", {}, ""}, &response);
  EXPECT_IO_ERROR(s);
  EXPECT_EQ(response.status, 0);
}

#endif  // LSM_TEST_WITH_CURL

}  // namespace
}  // namespace lsm
