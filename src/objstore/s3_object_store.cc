// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The object store in an S3 bucket (lsm/s3_object_store.h). Each call of
// the store is one S3 request, or a few: a listing takes one per page of
// keys, a deletion of many objects one per 1000 keys, a large object one per
// part. Every request is signed afresh and retried with random exponential
// backoff while S3 asks for a retry.
#include "objstore/s3_object_store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/http.h"
#include "objstore/object_key.h"
#include "objstore/s3_signer.h"
#include "objstore/s3_xml.h"
#include "util/md5.h"

namespace lsm {

namespace {

constexpr int kMaxBackoffMs = 600000;
constexpr int kMaxListPageSize = 1000;
constexpr int kMaxDeleteBatchSize = 1000;
constexpr size_t kMaxParts = 10000;
// Attempts to abort a multipart upload: an upload that stays costs money
// until a lifecycle rule removes it, but a destructor should not wait long.
constexpr int kAbortAttempts = 3;

// A request of the store, before it is signed.
struct Call {
  explicit Call(std::string m, std::string k = "")
      : method(std::move(m)), key(std::move(k)) {}

  std::string method;
  // The object; empty for a request on the bucket.
  std::string key;
  // Names and values, not encoded.
  std::vector<std::pair<std::string, std::string>> query;
  std::vector<HttpHeader> headers;
  std::string_view body;
  // A 200 answer may still carry an <Error> document, which S3 does for
  // CompleteMultipartUpload and DeleteObjects.
  bool error_in_ok_body = false;
  int max_attempts = 0;  // 0: the store's
  // If not null and set, the call is not worth another attempt.
  const std::atomic<bool>* cancelled = nullptr;

  std::string Describe() const {
    std::string out = method + " " + (key.empty() ? "the bucket" : key);
    for (size_t i = 0; i < query.size(); ++i) {
      const auto& name = query[i].first;
      if (name == "uploads" || name == "uploadId" || name == "partNumber" ||
          name == "list-type" || name == "delete") {
        out += (i == 0 ? "?" : "&") + name;
      }
    }
    return out;
  }
};

// A final answer to a call: what S3 said, once it no longer asked for a
// retry.
struct Answer {
  HttpResponse response;
  // From the <Error> document of the answer, if it has one.
  s3::S3Error error;
  bool failed = false;  // an error status, or an <Error> in a 200 answer
};

bool ParseUint64(std::string_view text, uint64_t* value) {
  if (text.empty() || text.size() > 20) {
    return false;
  }
  uint64_t v = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    const auto digit = static_cast<uint64_t>(c - '0');
    if (v > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
      return false;
    }
    v = v * 10 + digit;
  }
  *value = v;
  return true;
}

// Whether S3 asks to send the request again: throttling, a server error, a
// timeout on its side, a race of conditional requests.
bool IsRetryable(int status, const std::string& code) {
  if (code == "RequestTimeout" || code == "RequestTimeTooSkewed" ||
      code == "InternalError" || code == "SlowDown" ||
      code == "ServiceUnavailable" || code == "Throttling" ||
      code == "ThrottlingException" || code == "OperationAborted" ||
      code == "ConditionalRequestConflict" || code == "ExpiredToken") {
    return true;
  }
  return status == 408 || status == 429 || status == 500 || status == 502 ||
         status == 503 || status == 504;
}

std::string AnswerText(const Answer& answer) {
  std::string out = std::to_string(answer.response.status);
  if (!answer.error.code.empty()) {
    out += " " + answer.error.code;
  }
  if (!answer.error.message.empty()) {
    out += ": " + answer.error.message;
  }
  return out;
}

class S3ObjectStore;

// Buffers what is appended and, once that is more than a part, uploads part
// after part. Up to upload_parallelism parts are under way at a time, each
// on a thread of the writer; an Append that has another part ready waits for
// room. The first part that fails cancels the rest, and fails the Append or
// the Close after it.
class S3ObjectWriter final : public ObjectWriter {
 public:
  S3ObjectWriter(S3ObjectStore* store, std::string key, WriteMode mode)
      : store_(store), key_(std::move(key)), mode_(mode) {}
  ~S3ObjectWriter() override;

  Status Append(std::string_view data) override;
  Status Close() override;

 private:
  struct Part {
    size_t number = 0;
    std::string data;
  };

  // Uploads the next part, or hands it to a thread.
  Status UploadPart(std::string_view data);
  // The work of a thread: uploads queued parts until told to stop.
  void UploadQueuedParts();
  // The part has been uploaded, or not.
  void FinishPart(size_t number, const Status& s, std::string etag);
  // Waits until the parts handed over are done, and ends the threads. The
  // first error of a part.
  Status FinishParts();
  void Abort();

  S3ObjectStore* const store_;
  const std::string key_;
  const WriteMode mode_;
  std::string buffer_;
  // Of the multipart upload, once one started; does not change while a
  // thread runs.
  std::string upload_id_;
  size_t parts_ = 0;  // handed over so far
  Status status_;     // the first error of an Append
  bool closed_ = false;
  Status close_status_;

  std::vector<std::thread> threads_;
  std::atomic<bool> part_failed_{false};  // no other part matters any more
  std::mutex mu_;
  std::condition_variable work_;  // a part is queued, or stop_ is set
  std::condition_variable room_;  // a part is done
  // Guarded by mu_:
  std::deque<Part> queue_;
  size_t under_way_ = 0;  // queued, or being uploaded
  bool stop_ = false;
  std::vector<std::string> etags_;  // by part, from 0
  Status part_status_;              // the first error of a part
};

class S3ObjectStore final : public ObjectStore {
 public:
  S3ObjectStore(const S3Options& options, const s3::StoreHooks& hooks,
                std::shared_ptr<HttpClient> http, s3::UrlParts endpoint)
      : options_(options),
        hooks_(hooks),
        http_(std::move(http)),
        endpoint_(std::move(endpoint)),
        random_(hooks.seed != 0 ? hooks.seed : std::random_device()()) {
    if (options_.virtual_hosted_style) {
      host_ = options_.bucket + "." + endpoint_.host;
      bucket_path_ = "/";
    } else {
      host_ = endpoint_.host;
      bucket_path_ = "/" + s3::UriEncode(options_.bucket, false);
    }
  }

  Status NewWriter(const std::string& key, WriteMode mode,
                   std::unique_ptr<ObjectWriter>* result) override {
    result->reset();
    Status s = CheckObjectKey(key);
    if (s.ok()) {
      *result = std::make_unique<S3ObjectWriter>(this, key, mode);
    }
    return s;
  }

  Status GetRange(const std::string& key, uint64_t offset, size_t n,
                  std::string* data) override {
    data->clear();
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      return s;
    }
    if (n == 0) {
      uint64_t size;
      return GetSize(key, &size);  // only whether it exists
    }
    Call call("GET", key);
    const uint64_t kMax = std::numeric_limits<int64_t>::max();
    if (offset > 0 || n < kMax) {
      std::string range = "bytes=" + std::to_string(offset) + "-";
      if (n < kMax && offset <= kMax - n) {
        range += std::to_string(offset + n - 1);
      }
      call.headers.push_back({"range", range});
    }
    Answer answer;
    s = Execute(call, &answer);
    if (!s.ok()) {
      return s;
    }
    HttpResponse& response = answer.response;
    if (response.status == 416) {
      return Status::OK();  // the offset is at or past the end
    }
    if (response.status == 200) {
      // The whole object: a request without a range, or a service that
      // ignored it.
      if (offset < response.body.size()) {
        data->assign(
            response.body, static_cast<size_t>(offset),
            std::min(n, response.body.size() - static_cast<size_t>(offset)));
      }
      return Status::OK();
    }
    if (response.status == 206) {
      if (response.body.size() > n) {
        return Status::IOError(call.Describe() + ": " +
                               std::to_string(response.body.size()) +
                               " bytes for a range of " + std::to_string(n));
      }
      *data = std::move(response.body);
      return Status::OK();
    }
    return ErrorStatus(call, answer);
  }

  Status GetSize(const std::string& key, uint64_t* size) override {
    *size = 0;
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      return s;
    }
    const Call call("HEAD", key);
    Answer answer;
    s = Execute(call, &answer);
    if (!s.ok()) {
      return s;
    }
    if (answer.failed) {
      return ErrorStatus(call, answer);
    }
    const std::string* length = answer.response.FindHeader("Content-Length");
    if (length == nullptr || !ParseUint64(*length, size)) {
      *size = 0;
      return Status::IOError(call.Describe() + ": no Content-Length");
    }
    return Status::OK();
  }

  Status List(const std::string& prefix, const std::string& start_after,
              std::vector<ObjectInfo>* result) override {
    result->clear();
    Status s = CheckObjectKeyText(prefix, "the prefix");
    if (s.ok()) {
      s = CheckObjectKeyText(start_after, "start_after");
    }
    if (!s.ok()) {
      return s;
    }
    std::vector<ObjectInfo> objects;
    std::string token;
    while (true) {
      Call call("GET");
      call.query = {{"list-type", "2"},
                    {"encoding-type", "url"},
                    {"max-keys", std::to_string(hooks_.list_page_size)}};
      if (!prefix.empty()) {
        call.query.emplace_back("prefix", prefix);
      }
      if (!token.empty()) {
        call.query.emplace_back("continuation-token", token);
      } else if (!start_after.empty()) {
        call.query.emplace_back("start-after", start_after);
      }
      Answer answer;
      s = Execute(call, &answer);
      if (s.ok() && answer.failed) {
        s = ErrorStatus(call, answer);
      }
      s3::ListPage page;
      if (s.ok()) {
        s = s3::ParseListObjectsV2(answer.response.body, &page);
        if (!s.ok()) {
          s = Status::IOError(call.Describe() + ": " + s.message());
        }
      }
      if (!s.ok()) {
        return s;
      }
      for (ObjectInfo& info : page.objects) {
        const std::string& last =
            objects.empty() ? start_after : objects.back().key;
        if (!info.key.starts_with(prefix) || info.key <= last) {
          return Status::IOError(call.Describe() +
                                 ": the listing is out of order at \"" +
                                 info.key + "\"");
        }
        objects.push_back(std::move(info));
      }
      if (!page.truncated) {
        break;
      }
      if (page.next_continuation_token == token) {
        return Status::IOError(call.Describe() +
                               ": the listing does not advance");
      }
      token = std::move(page.next_continuation_token);
    }
    *result = std::move(objects);
    return Status::OK();
  }

  Status Delete(const std::string& key) override {
    Status s = CheckObjectKey(key);
    if (!s.ok()) {
      return s;
    }
    const Call call("DELETE", key);
    Answer answer;
    s = Execute(call, &answer);
    // A missing object is deleted already; a missing bucket is an error.
    if (s.ok() && answer.failed &&
        (answer.response.status != 404 ||
         answer.error.code == "NoSuchBucket")) {
      s = ErrorStatus(call, answer);
    }
    return s;
  }

  Status DeleteMany(const std::vector<std::string>& keys,
                    std::vector<std::string>* failed) override {
    Status s = CheckObjectKeys(keys, failed);
    if (!s.ok()) {
      return s;
    }
    DeleteOutcome outcome{Status::OK(), failed};
    const auto batch_size = static_cast<size_t>(hooks_.delete_batch_size);
    std::vector<std::string> batch;
    for (const std::string& key : keys) {
      if (!s3::XmlCanHoldKey(key)) {
        outcome.Add(key, Delete(key));
        continue;
      }
      batch.push_back(key);
      if (batch.size() == batch_size) {
        DeleteBatch(std::move(batch), &outcome);
        batch.clear();
      }
    }
    DeleteBatch(std::move(batch), &outcome);
    return outcome.first;
  }

  // A whole object in one request.
  Status PutObject(const std::string& key, WriteMode mode,
                   std::string_view data) {
    Call call("PUT", key);
    call.body = data;
    if (mode == WriteMode::kIfAbsent) {
      call.headers.push_back({"if-none-match", "*"});
    }
    Answer answer;
    Status s = Execute(call, &answer);
    if (s.ok() && answer.failed) {
      s = ErrorStatus(call, answer);
    }
    return s;
  }

  Status StartUpload(const std::string& key, std::string* upload_id) {
    Call call("POST", key);
    call.query = {{"uploads", ""}};
    Answer answer;
    Status s = Execute(call, &answer);
    if (s.ok() && answer.failed) {
      s = ErrorStatus(call, answer);
    }
    if (s.ok()) {
      s = s3::ParseInitiateMultipartUpload(answer.response.body, upload_id);
      if (!s.ok()) {
        s = Status::IOError(call.Describe() + ": " + s.message());
      }
    }
    return s;
  }

  Status PutPart(const std::string& key, const std::string& upload_id,
                 size_t number, std::string_view data,
                 const std::atomic<bool>* cancelled, std::string* etag) {
    Call call("PUT", key);
    call.cancelled = cancelled;
    call.query = {{"partNumber", std::to_string(number)},
                  {"uploadId", upload_id}};
    call.body = data;
    Answer answer;
    Status s = Execute(call, &answer);
    if (s.ok() && answer.failed) {
      s = ErrorStatus(call, answer);
    }
    if (s.ok()) {
      const std::string* value = answer.response.FindHeader("ETag");
      if (value == nullptr || value->empty()) {
        return Status::IOError(call.Describe() + ": no ETag");
      }
      *etag = *value;
    }
    return s;
  }

  Status CompleteUpload(const std::string& key, WriteMode mode,
                        const std::string& upload_id,
                        const std::vector<std::string>& etags) {
    const std::string body = s3::CompleteMultipartUploadBody(etags);
    Call call("POST", key);
    call.query = {{"uploadId", upload_id}};
    call.body = body;
    call.error_in_ok_body = true;
    if (mode == WriteMode::kIfAbsent) {
      call.headers.push_back({"if-none-match", "*"});
    }
    Answer answer;
    Status s = Execute(call, &answer);
    if (s.ok() && answer.failed) {
      s = ErrorStatus(call, answer);
    }
    return s;
  }

  void AbortUpload(const std::string& key, const std::string& upload_id) {
    Call call("DELETE", key);
    call.query = {{"uploadId", upload_id}};
    call.max_attempts = kAbortAttempts;
    Answer answer;
    // What stays, a lifecycle rule removes.
    Execute(call, &answer).IgnoreError();
  }

  size_t part_size() const { return options_.part_size; }
  size_t upload_parallelism() const {
    return static_cast<size_t>(options_.upload_parallelism);
  }

 private:
  // What DeleteMany returns.
  struct DeleteOutcome {
    Status first;
    std::vector<std::string>* failed;

    void Add(const std::string& key, const Status& s) {
      if (s.ok()) {
        return;
      }
      if (failed != nullptr) {
        failed->push_back(key);
      }
      if (first.ok()) {
        first = s;
      }
    }
  };

  // Deletes the objects in one request; those that S3 asks to try again, in
  // another one after a wait.
  void DeleteBatch(std::vector<std::string> keys, DeleteOutcome* outcome) {
    for (int attempt = 0; !keys.empty(); ++attempt) {
      // One key needs no batch.
      Status s = Status::NotSupported("");
      std::vector<s3::DeleteError> errors;
      if (keys.size() > 1 && !no_delete_objects_.load()) {
        s = DeleteObjects(keys, &errors);
        if (s.is_not_supported()) {
          no_delete_objects_.store(true);
        }
      }
      if (s.is_not_supported()) {
        for (const std::string& key : keys) {
          outcome->Add(key, Delete(key));
        }
        return;
      }
      if (!s.ok()) {
        for (const std::string& key : keys) {
          outcome->Add(key, s);
        }
        return;
      }
      keys.clear();
      for (const s3::DeleteError& error : errors) {
        if (error.code == "NoSuchKey") {
          continue;  // deleted already
        }
        if (attempt + 1 < options_.max_attempts &&
            IsRetryable(/*status=*/0, error.code)) {
          keys.push_back(error.key);
          continue;
        }
        outcome->Add(error.key,
                     Status::IOError("DELETE " + error.key + ": " + error.code +
                                     ": " + error.message));
      }
      if (!keys.empty()) {
        Wait(attempt);
      }
    }
  }

  // One DeleteObjects request: the objects it did not delete, or an error
  // that says nothing about any of them. NotSupported if the service has no
  // such request.
  Status DeleteObjects(const std::vector<std::string>& keys,
                       std::vector<s3::DeleteError>* errors) {
    const std::string body = s3::DeleteObjectsBody(keys);
    const Md5Digest md5 = Md5Of(body);
    Call call("POST");
    call.query = {{"delete", ""}};
    // S3 demands it, although the signature may cover the body too.
    call.headers.push_back(
        {"content-md5",
         s3::Base64Encode(
             {reinterpret_cast<const char*>(md5.data()), md5.size()})});
    call.body = body;
    call.error_in_ok_body = true;
    Answer answer;
    Status s = Execute(call, &answer);
    if (!s.ok()) {
      return s;
    }
    if (answer.failed) {
      if (answer.response.status == 405 ||
          answer.error.code == "NotImplemented") {
        return Status::NotSupported(call.Describe() + ": " +
                                    AnswerText(answer));
      }
      return ErrorStatus(call, answer);
    }
    s = s3::ParseDeleteResult(answer.response.body, errors);
    if (!s.ok()) {
      return Status::IOError(call.Describe() + ": " + s.message());
    }
    const std::set<std::string_view> asked(keys.begin(), keys.end());
    for (const s3::DeleteError& error : *errors) {
      if (asked.count(error.key) == 0) {
        return Status::IOError(call.Describe() + ": an error for \"" +
                               error.key + "\", which it was not asked for");
      }
    }
    return Status::OK();
  }

  // Sends the call until S3 gives a final answer, or the attempts run out
  // (IOError). A final answer may still be an error: answer->failed.
  Status Execute(const Call& call, Answer* answer) {
    const std::string payload_hash =
        call.body.empty()       ? std::string(s3::kEmptyPayloadHash)
        : options_.sign_payload ? Sha256Hex(call.body)
                                : std::string(s3::kUnsignedPayload);
    std::string url = endpoint_.scheme + "://" + host_;
    if (call.key.empty()) {
      url += bucket_path_;
    } else {
      url += (bucket_path_ == "/" ? "/" : bucket_path_ + "/") +
             s3::UriEncode(call.key, true);
    }
    for (size_t i = 0; i < call.query.size(); ++i) {
      url += i == 0 ? "?" : "&";
      url += s3::UriEncode(call.query[i].first, false);
      if (!call.query[i].second.empty()) {
        url += "=" + s3::UriEncode(call.query[i].second, false);
      }
    }
    const int attempts =
        call.max_attempts > 0 ? call.max_attempts : options_.max_attempts;
    Status last;
    int attempt = 0;
    for (; attempt < attempts; ++attempt) {
      if (attempt > 0) {
        if (call.cancelled != nullptr && call.cancelled->load()) {
          break;
        }
        Wait(attempt - 1);
      }
      S3Credentials credentials = options_.credentials;
      if (options_.credentials_provider) {
        Status s = options_.credentials_provider(&credentials);
        if (!s.ok()) {
          return Status::IOError(call.Describe() +
                                 ": no credentials: " + s.to_string());
        }
      }
      HttpRequest request;
      request.method = call.method;
      request.url = url;
      request.headers.push_back({"host", host_});
      request.headers.insert(request.headers.end(), call.headers.begin(),
                             call.headers.end());
      request.body = call.body;
      s3::SignRequest(credentials, options_.region, Now(), payload_hash,
                      &request);
      *answer = Answer();
      Status s = http_->Send(request, &answer->response);
      if (!s.ok()) {
        last = Status::IOError(call.Describe() + ": " + s.message());
        continue;
      }
      const int status = answer->response.status;
      if (status >= 300 || status < 200) {
        answer->failed = true;
        s3::ParseErrorDocument(answer->response.body, &answer->error);
      } else if (call.error_in_ok_body &&
                 s3::ParseErrorDocument(answer->response.body,
                                        &answer->error)) {
        answer->failed = true;
      }
      if (!answer->failed || !IsRetryable(status, answer->error.code)) {
        return Status::OK();
      }
      if (answer->error.code == "RequestTimeTooSkewed") {
        CorrectClock(answer->response);
      }
      last = Status::IOError(call.Describe() + ": " + AnswerText(*answer));
    }
    *answer = Answer();
    return Status::IOError(last.message() + " (after " +
                           std::to_string(attempt) + " attempts)");
  }

  // The status of a final answer that failed.
  Status ErrorStatus(const Call& call, const Answer& answer) const {
    const int status = answer.response.status;
    const std::string what = call.Describe() + ": " + AnswerText(answer);
    if (status == 404 && (call.method == "GET" || call.method == "HEAD") &&
        !call.key.empty() && answer.error.code != "NoSuchBucket") {
      return Status::NotFound(call.key);
    }
    if (status == 412) {
      return Status::AlreadyExists(call.key);
    }
    if (status == 501) {
      return Status::NotSupported(what);
    }
    return Status::IOError(what);
  }

  int64_t Now() const {
    const int64_t now =
        hooks_.now ? hooks_.now()
                   : std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    return now + clock_offset_.load();
  }

  // Follows the clock of S3, from the Date header of an answer that found
  // the signature's time too far off.
  void CorrectClock(const HttpResponse& response) {
    const std::string* date = response.FindHeader("Date");
    int64_t server;
    if (date != nullptr && s3::ParseHttpDate(*date, &server)) {
      clock_offset_.store(server - (Now() - clock_offset_.load()));
    }
  }

  void Wait(int retry) {
    int64_t limit = options_.initial_backoff_ms;
    for (int i = 0; i < retry && limit < options_.max_backoff_ms; ++i) {
      limit *= 2;
    }
    limit = std::min<int64_t>(limit, options_.max_backoff_ms);
    int64_t ms;
    {
      std::lock_guard<std::mutex> l(random_mu_);
      ms = std::uniform_int_distribution<int64_t>(0, limit)(random_);
    }
    if (hooks_.sleep) {
      hooks_.sleep(static_cast<int>(ms));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
  }

  const S3Options options_;
  const s3::StoreHooks hooks_;
  const std::shared_ptr<HttpClient> http_;
  const s3::UrlParts endpoint_;
  std::string host_;         // the Host header
  std::string bucket_path_;  // "/bucket", or "/" in virtual-hosted style
  std::atomic<int64_t> clock_offset_{0};
  // The service refused DeleteObjects: objects are deleted one by one.
  std::atomic<bool> no_delete_objects_{false};
  std::mutex random_mu_;
  std::mt19937_64 random_;
};

S3ObjectWriter::~S3ObjectWriter() {
  if (!closed_) {
    Abort();
  }
}

Status S3ObjectWriter::Append(std::string_view data) {
  if (closed_) {
    return Status::IOError(key_ + ": the writer is closed");
  }
  if (!status_.ok()) {
    return status_;
  }
  buffer_.append(data);
  const size_t part_size = store_->part_size();
  size_t uploaded = 0;
  // A part is uploaded once more bytes follow it: an object of exactly
  // part_size bytes stays one PUT.
  while (buffer_.size() - uploaded > part_size) {
    status_ = UploadPart(std::string_view(buffer_).substr(uploaded, part_size));
    if (!status_.ok()) {
      return status_;
    }
    uploaded += part_size;
  }
  buffer_.erase(0, uploaded);
  return Status::OK();
}

Status S3ObjectWriter::UploadPart(std::string_view data) {
  if (parts_ == kMaxParts) {
    return Status::IOError(key_ + ": an object of more than " +
                           std::to_string(kMaxParts) + " parts");
  }
  if (upload_id_.empty()) {
    Status s = store_->StartUpload(key_, &upload_id_);
    if (!s.ok()) {
      return s;
    }
  }
  const size_t number = ++parts_;
  const size_t parallelism = store_->upload_parallelism();
  std::unique_lock<std::mutex> l(mu_);
  etags_.resize(parts_);
  room_.wait(l, [&] { return under_way_ < parallelism; });
  if (!part_status_.ok()) {
    return part_status_;
  }
  ++under_way_;
  // A thread for each part under way, as long as there are threads to have.
  if (parallelism > 1 && threads_.size() < under_way_) {
    try {
      threads_.emplace_back([this] { UploadQueuedParts(); });
    } catch (const std::system_error&) {
      // The threads there are take the part, or this one if there is none.
    }
  }
  if (!threads_.empty()) {
    queue_.push_back(Part{number, std::string(data)});
    work_.notify_one();
    return Status::OK();
  }
  l.unlock();
  std::string etag;
  Status s = store_->PutPart(key_, upload_id_, number, data, nullptr, &etag);
  FinishPart(number, s, std::move(etag));
  return s;
}

void S3ObjectWriter::UploadQueuedParts() {
  while (true) {
    Part part;
    {
      std::unique_lock<std::mutex> l(mu_);
      work_.wait(l, [&] { return stop_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;
      }
      part = std::move(queue_.front());
      queue_.pop_front();
    }
    std::string etag;
    Status s;
    if (!part_failed_.load()) {
      s = store_->PutPart(key_, upload_id_, part.number, part.data,
                          &part_failed_, &etag);
    }
    std::string().swap(part.data);  // before another part takes its place
    FinishPart(part.number, s, std::move(etag));
  }
}

void S3ObjectWriter::FinishPart(size_t number, const Status& s,
                                std::string etag) {
  {
    std::lock_guard<std::mutex> l(mu_);
    etags_[number - 1] = std::move(etag);
    if (!s.ok() && part_status_.ok()) {
      part_status_ = s;
      part_failed_.store(true);
    }
    --under_way_;
  }
  room_.notify_one();
}

Status S3ObjectWriter::FinishParts() {
  {
    std::lock_guard<std::mutex> l(mu_);
    stop_ = true;
  }
  work_.notify_all();
  for (std::thread& thread : threads_) {
    thread.join();
  }
  threads_.clear();
  std::lock_guard<std::mutex> l(mu_);
  return part_status_;
}

Status S3ObjectWriter::Close() {
  if (closed_) {
    return close_status_;
  }
  closed_ = true;
  Status s = status_;
  if (s.ok() && upload_id_.empty()) {
    s = store_->PutObject(key_, mode_, buffer_);
  } else if (s.ok()) {
    if (!buffer_.empty()) {
      s = UploadPart(buffer_);
    }
    if (s.ok()) {
      s = FinishParts();
    }
    if (s.ok()) {
      s = store_->CompleteUpload(key_, mode_, upload_id_, etags_);
    }
  }
  if (!s.ok()) {
    Abort();
  }
  buffer_.clear();
  buffer_.shrink_to_fit();
  close_status_ = s;
  return s;
}

void S3ObjectWriter::Abort() {
  // No request for a part may be under way: S3 could keep a part that
  // arrives after the upload was aborted.
  part_failed_.store(true);
  FinishParts().IgnoreError();
  if (!upload_id_.empty()) {
    store_->AbortUpload(key_, upload_id_);
    upload_id_.clear();
  }
}

}  // namespace

namespace s3 {

Status NewS3ObjectStore(const S3Options& options, const StoreHooks& hooks,
                        std::unique_ptr<ObjectStore>* result) {
  result->reset();
  UrlParts endpoint;
  if (!SplitUrl(options.endpoint, &endpoint) || endpoint.path != "/" ||
      !endpoint.query.empty() ||
      options.endpoint.find('?') != std::string::npos) {
    return Status::InvalidArgument(
        "S3 endpoint \"" + options.endpoint +
        "\" is not http(s)://host[:port] without a path");
  }
  if (options.bucket.empty() ||
      options.bucket.find_first_of("/?#% ") != std::string::npos) {
    return Status::InvalidArgument("S3 bucket \"" + options.bucket +
                                   "\" is not a bucket name");
  }
  if (options.region.empty()) {
    return Status::InvalidArgument("S3 region is empty");
  }
  if (!options.credentials_provider &&
      (options.credentials.access_key_id.empty() ||
       options.credentials.secret_access_key.empty())) {
    return Status::InvalidArgument("S3 credentials are empty");
  }
  if (options.max_attempts < 1 || options.max_attempts > kMaxS3Attempts) {
    return Status::InvalidArgument("S3 max_attempts is out of [1, " +
                                   std::to_string(kMaxS3Attempts) + "]");
  }
  if (options.max_backoff_ms < 1 || options.max_backoff_ms > kMaxBackoffMs ||
      options.initial_backoff_ms < 1 ||
      options.initial_backoff_ms > options.max_backoff_ms) {
    return Status::InvalidArgument(
        "S3 backoff: initial_backoff_ms must be in [1, max_backoff_ms], "
        "max_backoff_ms in [1, " +
        std::to_string(kMaxBackoffMs) + "]");
  }
  if (options.part_size < hooks.min_part_size ||
      options.part_size > kMaxS3PartSize) {
    return Status::InvalidArgument("S3 part_size is out of [" +
                                   std::to_string(hooks.min_part_size) + ", " +
                                   std::to_string(kMaxS3PartSize) + "]");
  }
  if (options.upload_parallelism < 1 ||
      options.upload_parallelism > kMaxS3UploadParallelism) {
    return Status::InvalidArgument("S3 upload_parallelism is out of [1, " +
                                   std::to_string(kMaxS3UploadParallelism) +
                                   "]");
  }
  if (!options.sign_payload && endpoint.scheme != "https") {
    return Status::InvalidArgument(
        "S3 sign_payload can be off only for an https endpoint: nothing else "
        "would protect the bodies of requests on the way");
  }
  if (hooks.delete_batch_size < 1 ||
      hooks.delete_batch_size > kMaxDeleteBatchSize) {
    return Status::InvalidArgument("S3 deletion size is out of [1, 1000]");
  }
  if (hooks.list_page_size < 1 || hooks.list_page_size > kMaxListPageSize) {
    return Status::InvalidArgument("S3 list page size is out of [1, 1000]");
  }
  std::shared_ptr<HttpClient> http = options.http;
  if (http == nullptr) {
    std::unique_ptr<HttpClient> curl;
    Status s = NewCurlHttpClient(CurlHttpOptions(), &curl);
    if (!s.ok()) {
      return s;
    }
    http = std::move(curl);
  }
  *result = std::make_unique<S3ObjectStore>(options, hooks, std::move(http),
                                            std::move(endpoint));
  return Status::OK();
}

}  // namespace s3

Status NewS3ObjectStore(const S3Options& options,
                        std::unique_ptr<ObjectStore>* result) {
  return s3::NewS3ObjectStore(options, s3::StoreHooks(), result);
}

}  // namespace lsm
