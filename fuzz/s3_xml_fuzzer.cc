// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What the S3 store reads from the network, on arbitrary bytes: the XML of
// its answers, the Date header and URL-encoded keys.
//
// Oracle:
//  * ParseXml returns OK or Corruption. A document it reads, written out
//    again (names, escaped text, children), reads back to the same tree, no
//    deeper than kMaxXmlDepth.
//  * ParseListObjectsV2 returns OK or Corruption. A page it reads holds only
//    valid keys, and a token if it is truncated; written out again as a
//    listing, plain or URL-encoded, it reads back to the same page.
//  * ParseErrorDocument and ParseInitiateMultipartUpload agree with the
//    tree: an <Error> root; an InitiateMultipartUploadResult with an UploadId.
//  * ParseDeleteResult returns OK or Corruption. Every error it reads names a
//    key; the errors, written out again, read back the same. The keys that
//    DeleteObjectsBody writes read back as they were.
//  * UriDecode, when it decodes the bytes, decodes their encoding back to
//    the same text; UriEncode of any bytes decodes back to them.
//  * ParseHttpDate accepts only dates whose fields are in range, and the
//    time it gives is that of the fields.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "fuzz_util.h"
#include "lsm/object_store.h"
#include "objstore/s3_signer.h"
#include "objstore/s3_xml.h"

namespace lsm::fuzz {

std::vector<std::string> SeedInputs() {
  return {
      "",
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
      "<Name>bucket</Name><Prefix>db/</Prefix><KeyCount>2</KeyCount>"
      "<MaxKeys>2</MaxKeys><EncodingType>url</EncodingType>"
      "<IsTruncated>true</IsTruncated>"
      "<Contents><Key>db/a%20b%2Bc</Key><Size>10</Size>"
      "<ETag>&quot;abc&quot;</ETag></Contents>"
      "<Contents><Key>db/sst/000007.sst</Key><Size>4096</Size></Contents>"
      "<NextContinuationToken>token+/=</NextContinuationToken>"
      "</ListBucketResult>",
      "<ListBucketResult><IsTruncated>false</IsTruncated>"
      "<Contents><Key>k&amp;&lt;&#x263A;&#65;</Key><Size>0</Size></Contents>"
      "</ListBucketResult>",
      "<?xml version=\"1.0\"?><Error><Code>SlowDown</Code>"
      "<Message>Please reduce your request rate.</Message>"
      "<RequestId>4442587FB7D0A2F9</RequestId></Error>",
      "<InitiateMultipartUploadResult><Bucket>b</Bucket><Key>k</Key>"
      "<UploadId>VXBsb2FkIElE</UploadId></InitiateMultipartUploadResult>",
      s3::CompleteMultipartUploadBody({"\"e1\"", "\"e2\""}),
      "<DeleteResult><Deleted><Key>a</Key></Deleted><Error><Key>b&amp;</Key>"
      "<Code>AccessDenied</Code><Message>no</Message></Error></DeleteResult>",
      s3::DeleteObjectsBody({"db/sst/000007.sst", "a&b"}),
      "<!-- c --><s3:a x='1' y=\"2\"><![CDATA[<raw>]]><?pi?><b/>t<!--x-->"
      "</s3:a>\n",
      "Sun, 06 Nov 1994 08:49:37 GMT",
      "Thu, 29 Feb 2024 23:59:60 GMT",
      "db/%E2%98%BA+key%2F%7e",
  };
}

}  // namespace lsm::fuzz

namespace {

using lsm::Status;
using lsm::s3::XmlElement;

void Write(const XmlElement& e, std::string* out) {
  *out += "<" + e.name + ">" + lsm::s3::XmlEscape(e.text);
  for (const XmlElement& child : e.children) {
    Write(child, out);
  }
  *out += "</" + e.name + ">";
}

bool Same(const XmlElement& a, const XmlElement& b) {
  if (a.name != b.name || a.text != b.text ||
      a.children.size() != b.children.size()) {
    return false;
  }
  for (size_t i = 0; i < a.children.size(); ++i) {
    if (!Same(a.children[i], b.children[i])) {
      return false;
    }
  }
  return true;
}

size_t Depth(const XmlElement& e) {
  size_t deepest = 0;
  for (const XmlElement& child : e.children) {
    deepest = std::max(deepest, Depth(child));
  }
  return deepest + 1;
}

std::string ListingOf(const lsm::s3::ListPage& page, bool url) {
  std::string out = "<ListBucketResult>";
  if (url) {
    out += "<EncodingType>url</EncodingType>";
  }
  for (const lsm::ObjectInfo& info : page.objects) {
    const std::string key = url ? lsm::s3::UriEncode(info.key, false)
                                : lsm::s3::XmlEscape(info.key);
    out += "<Contents><Key>" + key + "</Key><Size>" +
           std::to_string(info.size) + "</Size></Contents>";
  }
  out += std::string("<IsTruncated>") + (page.truncated ? "true" : "false") +
         "</IsTruncated>";
  if (!page.next_continuation_token.empty()) {
    out += "<NextContinuationToken>" +
           lsm::s3::XmlEscape(page.next_continuation_token) +
           "</NextContinuationToken>";
  }
  return out + "</ListBucketResult>";
}

bool SamePage(const lsm::s3::ListPage& a, const lsm::s3::ListPage& b) {
  if (a.truncated != b.truncated ||
      a.next_continuation_token != b.next_continuation_token ||
      a.objects.size() != b.objects.size()) {
    return false;
  }
  for (size_t i = 0; i < a.objects.size(); ++i) {
    if (a.objects[i].key != b.objects[i].key ||
        a.objects[i].size != b.objects[i].size) {
      return false;
    }
  }
  return true;
}

void CheckDeletion(std::string_view input, const Status& parsed,
                   const XmlElement& root) {
  std::vector<lsm::s3::DeleteError> errors;
  const Status s = lsm::s3::ParseDeleteResult(input, &errors);
  FUZZ_CHECK(s.ok() || s.is_corruption());
  FUZZ_CHECK(s.ok() || errors.empty());
  if (s.ok()) {
    FUZZ_CHECK(parsed.ok() && root.name == "DeleteResult");
    std::string written = "<DeleteResult>";
    for (const lsm::s3::DeleteError& error : errors) {
      FUZZ_CHECK(!error.key.empty());
      written += "<Error><Key>" + lsm::s3::XmlEscape(error.key) +
                 "</Key><Code>" + lsm::s3::XmlEscape(error.code) +
                 "</Code><Message>" + lsm::s3::XmlEscape(error.message) +
                 "</Message></Error>";
    }
    std::vector<lsm::s3::DeleteError> again;
    FUZZ_CHECK(
        lsm::s3::ParseDeleteResult(written + "</DeleteResult>", &again).ok());
    FUZZ_CHECK(again.size() == errors.size());
    for (size_t i = 0; i < errors.size(); ++i) {
      FUZZ_CHECK(again[i].key == errors[i].key &&
                 again[i].code == errors[i].code &&
                 again[i].message == errors[i].message);
    }
  }
  if (lsm::CheckObjectKey(input).ok() && lsm::s3::XmlCanHoldKey(input)) {
    const std::string key(input);
    XmlElement body;
    FUZZ_CHECK(
        lsm::s3::ParseXml(lsm::s3::DeleteObjectsBody({key, "k"}), &body).ok());
    FUZZ_CHECK(body.children.size() == 3);
    const XmlElement* first = body.children[1].Child("Key");
    FUZZ_CHECK(first != nullptr && first->text == key);
  }
}

void CheckXml(std::string_view input) {
  XmlElement root;
  const Status s = lsm::s3::ParseXml(input, &root);
  FUZZ_CHECK(s.ok() || s.is_corruption());
  if (s.ok()) {
    FUZZ_CHECK(Depth(root) <= lsm::s3::kMaxXmlDepth);
    std::string written;
    Write(root, &written);
    XmlElement again;
    FUZZ_CHECK(lsm::s3::ParseXml(written, &again).ok());
    FUZZ_CHECK(Same(root, again));
  }

  CheckDeletion(input, s, root);

  lsm::s3::S3Error error;
  const bool is_error = lsm::s3::ParseErrorDocument(input, &error);
  FUZZ_CHECK(is_error == (s.ok() && root.name == "Error"));
  if (is_error) {
    const XmlElement* code = root.Child("Code");
    FUZZ_CHECK(error.code == (code == nullptr ? "" : code->text));
  }

  std::string upload_id;
  const Status initiated =
      lsm::s3::ParseInitiateMultipartUpload(input, &upload_id);
  FUZZ_CHECK(initiated.ok() || initiated.is_corruption());
  FUZZ_CHECK(initiated.ok() == (!upload_id.empty()));
  if (initiated.ok()) {
    const XmlElement* id = root.Child("UploadId");
    FUZZ_CHECK(root.name == "InitiateMultipartUploadResult" && id != nullptr &&
               id->text == upload_id);
  }

  lsm::s3::ListPage page;
  const Status listed = lsm::s3::ParseListObjectsV2(input, &page);
  FUZZ_CHECK(listed.ok() || listed.is_corruption());
  if (!listed.ok()) {
    FUZZ_CHECK(page.objects.empty() && !page.truncated);
    return;
  }
  FUZZ_CHECK(s.ok() && root.name == "ListBucketResult");
  for (const lsm::ObjectInfo& info : page.objects) {
    FUZZ_CHECK(lsm::CheckObjectKey(info.key).ok());
  }
  FUZZ_CHECK(!page.truncated || !page.next_continuation_token.empty());
  for (const bool url : {false, true}) {
    lsm::s3::ListPage again;
    FUZZ_CHECK(lsm::s3::ParseListObjectsV2(ListingOf(page, url), &again).ok());
    FUZZ_CHECK(SamePage(page, again));
  }
}

void CheckUri(std::string_view input) {
  for (const bool keep_slash : {false, true}) {
    std::string decoded;
    FUZZ_CHECK(lsm::s3::UriDecode(lsm::s3::UriEncode(input, keep_slash), true,
                                  &decoded));
    FUZZ_CHECK(decoded == input);
  }
  for (const bool plus_is_space : {false, true}) {
    std::string decoded;
    if (lsm::s3::UriDecode(input, plus_is_space, &decoded)) {
      std::string again;
      FUZZ_CHECK(lsm::s3::UriDecode(lsm::s3::UriEncode(decoded, false),
                                    plus_is_space, &again));
      FUZZ_CHECK(again == decoded);
    }
  }
}

int Number(std::string_view digits) {
  int v = 0;
  for (const char c : digits) {
    v = v * 10 + (c - '0');
  }
  return v;
}

int DaysInMonth(int year, int month) {
  static constexpr int kDays[] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  return month == 2 && leap ? 29 : kDays[month - 1];
}

void CheckDate(std::string_view input) {
  int64_t seconds = 0;
  if (!lsm::s3::ParseHttpDate(input, &seconds)) {
    return;
  }
  // "Sun, 06 Nov 1994 08:49:37 GMT"
  static constexpr std::string_view kMonths =
      "JanFebMarAprMayJunJulAugSepOctNovDec";
  const size_t m = kMonths.find(input.substr(8, 3));
  FUZZ_CHECK(m != std::string_view::npos && m % 3 == 0);
  const int month = static_cast<int>(m / 3) + 1;
  const int day = Number(input.substr(5, 2));
  const int year = Number(input.substr(12, 4));
  const int hour = Number(input.substr(17, 2));
  const int minute = Number(input.substr(20, 2));
  const int second = Number(input.substr(23, 2));
  FUZZ_CHECK(day >= 1 && day <= 31 && hour <= 23 && minute <= 59 &&
             second <= 60);
  if (day <= DaysInMonth(year, month) && second <= 59) {
    char expected[80];
    std::snprintf(expected, sizeof(expected), "%04d%02d%02dT%02d%02d%02dZ",
                  year, month, day, hour, minute, second);
    FUZZ_CHECK(lsm::s3::AmzDate(seconds) == expected);
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view input(reinterpret_cast<const char*>(data), size);
  CheckXml(input);
  CheckUri(input);
  CheckDate(input);
  return 0;
}
