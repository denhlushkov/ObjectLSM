// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "objstore/s3_xml.h"

#include <cstdint>
#include <limits>

#include "objstore/object_key.h"
#include "objstore/s3_signer.h"

namespace lsm::s3 {

namespace {

bool IsNameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
         c == ':' || static_cast<unsigned char>(c) >= 0x80;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

void AppendUtf8(uint32_t code, std::string* out) {
  if (code < 0x80) {
    out->push_back(static_cast<char>(code));
  } else if (code < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (code >> 6)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (code >> 12)));
    out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (code >> 18)));
    out->push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
}

class Parser {
 public:
  explicit Parser(std::string_view text) : text_(text) {}

  Status Document(XmlElement* root) {
    Status s = Misc();
    if (!s.ok()) {
      return s;
    }
    if (!Peek("<")) {
      return Error("no root element");
    }
    s = Element(root, 1);
    if (s.ok()) {
      s = Misc();
    }
    if (s.ok() && pos_ != text_.size()) {
      s = Error("text after the root element");
    }
    return s;
  }

 private:
  Status Error(const std::string& what) const {
    return Status::Corruption("XML: " + what + " at byte " +
                              std::to_string(pos_));
  }

  bool Peek(std::string_view s) const {
    return text_.substr(pos_).starts_with(s);
  }

  void SkipSpace() {
    while (pos_ < text_.size() && IsSpace(text_[pos_])) {
      ++pos_;
    }
  }

  // Skips past the next `end`; false if there is none.
  bool SkipPast(std::string_view end) {
    const size_t found = text_.find(end, pos_);
    if (found == std::string_view::npos) {
      return false;
    }
    pos_ = found + end.size();
    return true;
  }

  // Spaces, comments and processing instructions.
  Status Misc() {
    while (true) {
      SkipSpace();
      if (Peek("<?")) {
        if (!SkipPast("?>")) {
          return Error("unterminated processing instruction");
        }
      } else if (Peek("<!--")) {
        if (!SkipPast("-->")) {
          return Error("unterminated comment");
        }
      } else if (Peek("<!")) {
        return Error("document type declarations are not read");
      } else {
        return Status::OK();
      }
    }
  }

  Status Name(std::string* name) {
    const size_t start = pos_;
    while (pos_ < text_.size() && IsNameChar(text_[pos_])) {
      ++pos_;
    }
    if (pos_ == start) {
      return Error("a name is missing");
    }
    std::string_view full = text_.substr(start, pos_ - start);
    const size_t colon = full.rfind(':');
    if (colon != std::string_view::npos) {
      full.remove_prefix(colon + 1);
    }
    if (full.empty()) {
      return Error("a name is missing");
    }
    *name = std::string(full);
    return Status::OK();
  }

  // Appends text up to the next "<", with entities decoded.
  Status CharacterData(std::string* out) {
    while (pos_ < text_.size() && text_[pos_] != '<') {
      const char c = text_[pos_];
      if (c != '&') {
        out->push_back(c);
        ++pos_;
        continue;
      }
      const size_t end = text_.find(';', pos_);
      if (end == std::string_view::npos || end - pos_ > 12) {
        return Error("an unterminated entity");
      }
      const std::string_view entity = text_.substr(pos_ + 1, end - pos_ - 1);
      if (entity == "amp") {
        out->push_back('&');
      } else if (entity == "lt") {
        out->push_back('<');
      } else if (entity == "gt") {
        out->push_back('>');
      } else if (entity == "quot") {
        out->push_back('"');
      } else if (entity == "apos") {
        out->push_back('\'');
      } else if (entity.size() > 1 && entity[0] == '#') {
        const bool hex = entity[1] == 'x';
        const std::string_view digits = entity.substr(hex ? 2 : 1);
        if (digits.empty()) {
          return Error("an empty character reference");
        }
        uint32_t code = 0;
        for (const char d : digits) {
          int v;
          if (d >= '0' && d <= '9') {
            v = d - '0';
          } else if (hex && d >= 'a' && d <= 'f') {
            v = d - 'a' + 10;
          } else if (hex && d >= 'A' && d <= 'F') {
            v = d - 'A' + 10;
          } else {
            return Error("a malformed character reference");
          }
          code = code * (hex ? 16 : 10) + static_cast<uint32_t>(v);
          if (code > 0x10FFFF) {
            return Error("a character reference above U+10FFFF");
          }
        }
        if (code == 0 || (code >= 0xD800 && code <= 0xDFFF)) {
          return Error("a character reference to no character");
        }
        AppendUtf8(code, out);
      } else {
        return Error("an unknown entity");
      }
      pos_ = end + 1;
    }
    return Status::OK();
  }

  Status Attributes(bool* empty_element) {
    while (true) {
      SkipSpace();
      if (Peek("/>")) {
        pos_ += 2;
        *empty_element = true;
        return Status::OK();
      }
      if (Peek(">")) {
        ++pos_;
        *empty_element = false;
        return Status::OK();
      }
      std::string name;
      Status s = Name(&name);
      if (!s.ok()) {
        return s;
      }
      SkipSpace();
      if (!Peek("=")) {
        return Error("an attribute without a value");
      }
      ++pos_;
      SkipSpace();
      if (pos_ >= text_.size() || (text_[pos_] != '"' && text_[pos_] != '\'')) {
        return Error("an unquoted attribute value");
      }
      const char quote = text_[pos_++];
      const size_t end = text_.find(quote, pos_);
      if (end == std::string_view::npos) {
        return Error("an unterminated attribute value");
      }
      pos_ = end + 1;
    }
  }

  Status Element(XmlElement* element, size_t depth) {
    if (depth > kMaxXmlDepth) {
      return Error("elements nested too deep");
    }
    if (++elements_ > kMaxXmlElements) {
      return Error("too many elements");
    }
    ++pos_;  // "<"
    Status s = Name(&element->name);
    bool empty = false;
    if (s.ok()) {
      s = Attributes(&empty);
    }
    if (!s.ok() || empty) {
      return s;
    }
    while (true) {
      s = CharacterData(&element->text);
      if (!s.ok()) {
        return s;
      }
      if (pos_ >= text_.size()) {
        return Error("an unclosed element <" + element->name + ">");
      }
      if (Peek("</")) {
        pos_ += 2;
        std::string name;
        s = Name(&name);
        if (!s.ok()) {
          return s;
        }
        SkipSpace();
        if (name != element->name || !Peek(">")) {
          return Error("a mismatched end tag </" + name + ">");
        }
        ++pos_;
        return Status::OK();
      }
      if (Peek("<!--")) {
        if (!SkipPast("-->")) {
          return Error("an unterminated comment");
        }
      } else if (Peek("<![CDATA[")) {
        const size_t start = pos_ + 9;
        if (!SkipPast("]]>")) {
          return Error("an unterminated CDATA section");
        }
        element->text.append(text_.substr(start, pos_ - 3 - start));
      } else if (Peek("<?")) {
        if (!SkipPast("?>")) {
          return Error("an unterminated processing instruction");
        }
      } else if (Peek("<!")) {
        return Error("a declaration inside an element");
      } else {
        element->children.emplace_back();
        s = Element(&element->children.back(), depth + 1);
        if (!s.ok()) {
          return s;
        }
      }
    }
  }

  const std::string_view text_;
  size_t pos_ = 0;
  size_t elements_ = 0;
};

bool ParseSize(std::string_view text, uint64_t* value) {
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

}  // namespace

const XmlElement* XmlElement::Child(std::string_view child_name) const {
  for (const XmlElement& child : children) {
    if (child.name == child_name) {
      return &child;
    }
  }
  return nullptr;
}

Status ParseXml(std::string_view text, XmlElement* root) {
  *root = XmlElement();
  Status s = Parser(text).Document(root);
  if (!s.ok()) {
    *root = XmlElement();
  }
  return s;
}

std::string XmlEscape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(c);
    }
  }
  return out;
}

bool ParseErrorDocument(std::string_view body, S3Error* error) {
  *error = S3Error();
  XmlElement root;
  if (!ParseXml(body, &root).ok() || root.name != "Error") {
    return false;
  }
  if (const XmlElement* code = root.Child("Code")) {
    error->code = code->text;
  }
  if (const XmlElement* message = root.Child("Message")) {
    error->message = message->text;
  }
  return true;
}

Status ParseListObjectsV2(std::string_view body, ListPage* page) {
  *page = ListPage();
  XmlElement root;
  Status s = ParseXml(body, &root);
  if (!s.ok()) {
    return s;
  }
  if (root.name != "ListBucketResult") {
    return Status::Corruption("a listing is <" + root.name + ">");
  }
  const XmlElement* encoding = root.Child("EncodingType");
  const bool url_encoded = encoding != nullptr && encoding->text == "url";
  ListPage result;
  for (const XmlElement& child : root.children) {
    if (child.name != "Contents") {
      continue;
    }
    const XmlElement* key = child.Child("Key");
    const XmlElement* size = child.Child("Size");
    ObjectInfo info;
    if (key == nullptr || size == nullptr ||
        !ParseSize(size->text, &info.size)) {
      return Status::Corruption("a listed object without a key or a size");
    }
    if (url_encoded) {
      if (!UriDecode(key->text, true, &info.key)) {
        return Status::Corruption("a listed key is not URL-encoded");
      }
    } else {
      info.key = key->text;
    }
    s = CheckObjectKey(info.key);
    if (!s.ok()) {
      return Status::Corruption("a listed key: " + s.message());
    }
    result.objects.push_back(std::move(info));
  }
  if (const XmlElement* truncated = root.Child("IsTruncated")) {
    if (truncated->text != "true" && truncated->text != "false") {
      return Status::Corruption("IsTruncated is \"" + truncated->text + "\"");
    }
    result.truncated = truncated->text == "true";
  }
  if (const XmlElement* token = root.Child("NextContinuationToken")) {
    result.next_continuation_token = token->text;
  }
  if (result.truncated && result.next_continuation_token.empty()) {
    return Status::Corruption("a truncated listing without a token");
  }
  *page = std::move(result);
  return Status::OK();
}

Status ParseInitiateMultipartUpload(std::string_view body,
                                    std::string* upload_id) {
  upload_id->clear();
  XmlElement root;
  Status s = ParseXml(body, &root);
  if (!s.ok()) {
    return s;
  }
  const XmlElement* id = root.Child("UploadId");
  if (root.name != "InitiateMultipartUploadResult" || id == nullptr ||
      id->text.empty()) {
    return Status::Corruption("no UploadId in the answer");
  }
  *upload_id = id->text;
  return Status::OK();
}

std::string CompleteMultipartUploadBody(const std::vector<std::string>& etags) {
  std::string body = "<CompleteMultipartUpload>";
  for (size_t i = 0; i < etags.size(); ++i) {
    body += "<Part><PartNumber>" + std::to_string(i + 1) +
            "</PartNumber><ETag>" + XmlEscape(etags[i]) + "</ETag></Part>";
  }
  body += "</CompleteMultipartUpload>";
  return body;
}

bool XmlCanHoldKey(std::string_view key) {
  return key.find("\xEF\xBF\xBE") == std::string_view::npos &&
         key.find("\xEF\xBF\xBF") == std::string_view::npos;
}

std::string DeleteObjectsBody(const std::vector<std::string>& keys) {
  std::string body =
      "<Delete xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
      "<Quiet>true</Quiet>";
  for (const std::string& key : keys) {
    body += "<Object><Key>" + XmlEscape(key) + "</Key></Object>";
  }
  body += "</Delete>";
  return body;
}

Status ParseDeleteResult(std::string_view body,
                         std::vector<DeleteError>* errors) {
  errors->clear();
  XmlElement root;
  Status s = ParseXml(body, &root);
  if (!s.ok()) {
    return s;
  }
  if (root.name != "DeleteResult") {
    return Status::Corruption("the result of a deletion is <" + root.name +
                              ">");
  }
  std::vector<DeleteError> result;
  for (const XmlElement& child : root.children) {
    if (child.name != "Error") {
      continue;
    }
    const XmlElement* key = child.Child("Key");
    if (key == nullptr || key->text.empty()) {
      return Status::Corruption("an error of a deletion without a key");
    }
    DeleteError error;
    error.key = key->text;
    if (const XmlElement* code = child.Child("Code")) {
      error.code = code->text;
    }
    if (const XmlElement* message = child.Child("Message")) {
      error.message = message->text;
    }
    result.push_back(std::move(error));
  }
  *errors = std::move(result);
  return Status::OK();
}

}  // namespace lsm::s3
