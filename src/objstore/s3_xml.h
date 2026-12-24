// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// The XML of S3: a small parser for the documents S3 answers with (a
// listing, an error, the start of a multipart upload, the errors of a
// deletion), and the documents the store sends (the parts of a multipart
// upload, the keys to delete). The answers come over
// the network, so the parser takes any bytes: a document it cannot read is
// Corruption (fuzz/s3_xml_fuzzer.cc).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/object_store.h"
#include "lsm/status.h"

namespace lsm::s3 {

// Limits of a document the parser reads.
inline constexpr size_t kMaxXmlDepth = 32;
inline constexpr size_t kMaxXmlElements = size_t{1} << 20;

struct XmlElement {
  // The name without a namespace prefix: "Key" for <s3:Key>.
  std::string name;
  // The character data directly inside the element, entities decoded.
  std::string text;
  std::vector<XmlElement> children;

  // The first child with this name, or null.
  const XmlElement* Child(std::string_view child_name) const;
};

// Parses a document: an optional prolog (XML declaration, comments,
// processing instructions), one root element, and optional comments after
// it. Attributes are read past, CDATA sections are text, a document type
// declaration is refused. Corruption if the text is not such a document.
Status ParseXml(std::string_view text, XmlElement* root);

// Escapes &, <, >, " and ' for element text.
std::string XmlEscape(std::string_view text);

// An <Error> document: S3's answer to a request that failed.
struct S3Error {
  std::string code;
  std::string message;
};

// True if body is an <Error> document, whose code and message it stores.
bool ParseErrorDocument(std::string_view body, S3Error* error);

// A page of a ListObjectsV2 answer.
struct ListPage {
  std::vector<ObjectInfo> objects;
  bool truncated = false;
  std::string next_continuation_token;
};

// Corruption unless body is a ListBucketResult whose keys are valid object
// keys (decoded if it names EncodingType "url"), whose sizes are numbers,
// and which names a continuation token if it is truncated.
Status ParseListObjectsV2(std::string_view body, ListPage* page);

// The UploadId of an InitiateMultipartUploadResult; Corruption if body is
// none or names none.
Status ParseInitiateMultipartUpload(std::string_view body,
                                    std::string* upload_id);

// The body of CompleteMultipartUpload: parts 1, 2, ... with these ETags.
std::string CompleteMultipartUploadBody(const std::vector<std::string>& etags);

// Whether an XML document can hold a valid object key as text: XML has no
// U+FFFE and no U+FFFF, not even as a character reference.
bool XmlCanHoldKey(std::string_view key);

// The body of DeleteObjects for these keys, which XmlCanHoldKey allows. It
// asks for a quiet answer, which names only the keys that were not deleted.
std::string DeleteObjectsBody(const std::vector<std::string>& keys);

// An object that DeleteObjects did not delete.
struct DeleteError {
  std::string key;
  std::string code;
  std::string message;
};

// The errors of a DeleteResult; Corruption if body is none, or if an error
// names no key.
Status ParseDeleteResult(std::string_view body,
                         std::vector<DeleteError>* errors);

}  // namespace lsm::s3
