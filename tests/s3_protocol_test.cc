// The protocol pieces of the S3 store, against published answers: SHA-256
// (FIPS 180-4 examples), HMAC-SHA256 (RFC 4231), Signature Version 4 (the
// examples of the S3 documentation), the URI encoding and dates around it,
// and the XML of S3's answers.
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "lsm/http.h"
#include "objstore/s3_signer.h"
#include "objstore/s3_xml.h"
#include "test_util.h"
#include "util/random.h"
#include "util/sha256.h"

namespace lsm {
namespace {

using s3::UrlParts;

// ----------------------------------------------------------------- SHA-256

TEST(Sha256Test, KnownAnswers) {
  EXPECT_EQ(Sha256Hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(Sha256Hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(
      Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(
      Sha256Hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"),
      "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  EXPECT_EQ(Sha256Hex(std::string(1000000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256Test, UpdatesInPiecesGiveTheSameDigest) {
  Random rnd(17);
  for (const size_t size : {0, 1, 55, 56, 63, 64, 65, 119, 128, 1000}) {
    const std::string data = test::RandomString(&rnd, size);
    const Sha256::Digest whole = Sha256Of(data);
    for (size_t cut = 0; cut <= size; cut += size < 70 ? 1 : 37) {
      for (const size_t second : {size_t{0}, (size - cut) / 2}) {
        Sha256 sha;
        sha.Update(std::string_view(data).substr(0, cut));
        sha.Update(std::string_view(data).substr(cut, second));
        sha.Update(std::string_view(data).substr(cut + second));
        EXPECT_EQ(sha.Finish(), whole) << size << " cut at " << cut;
      }
    }
  }
}

TEST(HmacSha256Test, Rfc4231) {
  EXPECT_EQ(HexEncode(AsBytes(HmacSha256(std::string(20, '\x0b'), "Hi There"))),
            "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  EXPECT_EQ(
      HexEncode(AsBytes(HmacSha256("Jefe", "what do ya want for nothing?"))),
      "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  // A key longer than a block is hashed first.
  EXPECT_EQ(HexEncode(AsBytes(HmacSha256(
                std::string(131, '\xaa'),
                "Test Using Larger Than Block-Size Key - Hash Key First"))),
            "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

TEST(HmacSha256Test, KeysAtTheBlockSize) {
  // A key of exactly one block is used as it is; one byte more is hashed.
  // Known answers from Python's hmac module, keys of bytes 0, 1, 2, ...
  std::string key;
  for (int i = 0; i < 65; ++i) {
    key.push_back(static_cast<char>(i));
  }
  EXPECT_EQ(HexEncode(AsBytes(HmacSha256(key.substr(0, 64), "lsm-hdv"))),
            "d5dca5ff3321f056216624052472e55999e2300bbb4d36daca78561239be73e6");
  EXPECT_EQ(HexEncode(AsBytes(HmacSha256(key, "lsm-hdv"))),
            "a55a1b0003d999205c183beb6076cb30a15a84ea894fb8d74a935094be7518f3");
}

TEST(HexEncodeTest, LowerCaseTwoDigitsPerByte) {
  EXPECT_EQ(HexEncode(std::string("\x00\x0f\xa0\xff", 4)), "000fa0ff");
  EXPECT_EQ(HexEncode(""), "");
}

// ------------------------------------------------- encodings and dates

TEST(UriEncodeTest, KeepsOnlyUnreservedBytes) {
  EXPECT_EQ(s3::UriEncode("AZaz09-_.~", false), "AZaz09-_.~");
  EXPECT_EQ(s3::UriEncode("a b/c+d%e", false), "a%20b%2Fc%2Bd%25e");
  EXPECT_EQ(s3::UriEncode("a b/c", true), "a%20b/c");
  EXPECT_EQ(s3::UriEncode("\xe6\x97\xa5", true), "%E6%97%A5");
  EXPECT_EQ(s3::UriEncode(std::string("\x00\x7f", 2), true), "%00%7F");
}

TEST(UriDecodeTest, ReversesTheEncodingAndRefusesBadEscapes) {
  Random rnd(5);
  for (int i = 0; i < 100; ++i) {
    const std::string text = test::RandomString(&rnd, rnd.Uniform(40));
    std::string decoded;
    ASSERT_TRUE(
        s3::UriDecode(s3::UriEncode(text, i % 2 == 0), false, &decoded));
    EXPECT_EQ(decoded, text);
  }
  std::string out;
  EXPECT_TRUE(s3::UriDecode("a+b%2b%2F", true, &out));
  EXPECT_EQ(out, "a b+/");
  EXPECT_TRUE(s3::UriDecode("a+b", false, &out));
  EXPECT_EQ(out, "a+b");
  for (const char* bad : {"%", "%4", "a%zz", "%g0", "x%"}) {
    EXPECT_FALSE(s3::UriDecode(bad, false, &out)) << bad;
  }
}

TEST(AmzDateTest, FormatsUtc) {
  EXPECT_EQ(s3::AmzDate(0), "19700101T000000Z");
  EXPECT_EQ(s3::AmzDate(1369353600), "20130524T000000Z");
  EXPECT_EQ(s3::AmzDate(951868799), "20000229T235959Z");  // a leap day
  EXPECT_EQ(s3::AmzDate(784111777), "19941106T084937Z");
  EXPECT_EQ(s3::AmzDate(4102444800), "21000101T000000Z");
}

TEST(HttpDateTest, ParsesTheFormatOfRfc9110) {
  int64_t seconds = 0;
  ASSERT_TRUE(s3::ParseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT", &seconds));
  EXPECT_EQ(seconds, 784111777);
  ASSERT_TRUE(s3::ParseHttpDate("Tue, 29 Feb 2000 23:59:59 GMT", &seconds));
  EXPECT_EQ(seconds, 951868799);
  for (const char* bad :
       {"", "Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 6 Nov 1994 08:49:37 GMT",
        "Sun, 06 Foo 1994 08:49:37 GMT", "Sun, 06 Nov 1994 24:49:37 GMT",
        "Sun, 06 Nov 1994 08:60:37 GMT", "Sun, 32 Nov 1994 08:49:37 GMT",
        "Sun, 00 Nov 1994 08:49:37 GMT", "Sun, 06 Nov 19x4 08:49:37 GMT",
        "Sunday, 06-Nov-94 08:49:37 GMT", "Sun, 06 Nov 1994 08:49:37 GMT "}) {
    EXPECT_FALSE(s3::ParseHttpDate(bad, &seconds)) << bad;
  }
}

TEST(SplitUrlTest, SplitsSchemeHostPathAndQuery) {
  UrlParts parts;
  ASSERT_TRUE(s3::SplitUrl("https://s3.amazonaws.com/b/k%20x?a=1&b", &parts));
  EXPECT_EQ(parts.scheme, "https");
  EXPECT_EQ(parts.host, "s3.amazonaws.com");
  EXPECT_EQ(parts.path, "/b/k%20x");
  EXPECT_EQ(parts.query, "a=1&b");
  ASSERT_TRUE(s3::SplitUrl("HTTP://127.0.0.1:9000", &parts));
  EXPECT_EQ(parts.scheme, "http");
  EXPECT_EQ(parts.host, "127.0.0.1:9000");
  EXPECT_EQ(parts.path, "/");
  EXPECT_EQ(parts.query, "");
  ASSERT_TRUE(s3::SplitUrl("http://h?x=1", &parts));
  EXPECT_EQ(parts.path, "/");
  EXPECT_EQ(parts.query, "x=1");
  for (const char* bad : {"", "s3.amazonaws.com/b", "ftp://h/", "http:///p"}) {
    EXPECT_FALSE(s3::SplitUrl(bad, &parts)) << bad;
  }
}

// ---------------------------------------------------- Signature Version 4

// The examples of "Signature Calculations for the Authorization Header:
// Transferring Payload in a Single Chunk" in the S3 documentation.
constexpr const char* kAccessKey = "AKIAIOSFODNN7EXAMPLE";
constexpr const char* kSecret = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
constexpr int64_t kExampleTime = 1369353600;  // 20130524T000000Z

std::string SignedAuthorization(HttpRequest request,
                                std::string_view payload_hash) {
  s3::SignRequest({kAccessKey, kSecret, ""}, "us-east-1", kExampleTime,
                  payload_hash, &request);
  const HttpResponse headers{0, request.headers, ""};
  const std::string* auth = headers.FindHeader("Authorization");
  return auth == nullptr ? "" : *auth;
}

TEST(SignatureV4Test, GetObjectExample) {
  HttpRequest request{
      "GET",
      "https://examplebucket.s3.amazonaws.com/test.txt",
      {{"Host", "examplebucket.s3.amazonaws.com"}, {"Range", "bytes=0-9"}},
      ""};
  EXPECT_EQ(SignedAuthorization(request, s3::kEmptyPayloadHash),
            "AWS4-HMAC-SHA256 "
            "Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/"
            "aws4_request, "
            "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date, "
            "Signature="
            "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
}

TEST(SignatureV4Test, PutObjectExample) {
  const std::string body = "Welcome to Amazon S3.";
  HttpRequest request{"PUT",
                      "https://examplebucket.s3.amazonaws.com/test%24file.text",
                      {{"Host", "examplebucket.s3.amazonaws.com"},
                       {"Date", "Fri, 24 May 2013 00:00:00 GMT"},
                       {"x-amz-storage-class", "REDUCED_REDUNDANCY"}},
                      body};
  EXPECT_EQ(Sha256Hex(body),
            "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072");
  const std::string auth = SignedAuthorization(request, Sha256Hex(body));
  EXPECT_NE(auth.find("SignedHeaders=date;host;x-amz-content-sha256;"
                      "x-amz-date;x-amz-storage-class, "),
            std::string::npos);
  EXPECT_TRUE(auth.ends_with(
      "Signature="
      "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd"));
}

TEST(SignatureV4Test, BucketRequestsWithAQuery) {
  // A parameter without a value is "name=" in the canonical query.
  HttpRequest lifecycle{"GET",
                        "https://examplebucket.s3.amazonaws.com/?lifecycle",
                        {{"Host", "examplebucket.s3.amazonaws.com"}},
                        ""};
  EXPECT_TRUE(SignedAuthorization(lifecycle, s3::kEmptyPayloadHash)
                  .ends_with("Signature=fea454ca298b7da1c68078a5d1bdbfbbe0d65c"
                             "699e0f91ac7a200a0136783543"));
  // Parameters are sorted by name.
  HttpRequest list{
      "GET",
      "https://examplebucket.s3.amazonaws.com/?prefix=J&max-keys=2",
      {{"Host", "examplebucket.s3.amazonaws.com"}},
      ""};
  EXPECT_TRUE(SignedAuthorization(list, s3::kEmptyPayloadHash)
                  .ends_with("Signature=34b48302e7b5fa45bde8084f4b7868a86f0a53"
                             "4bc59db6670ed5711ef69dc6f7"));
}

TEST(SignatureV4Test, CanonicalRequestNormalizesHeadersAndQuery) {
  UrlParts url;
  ASSERT_TRUE(s3::SplitUrl("http://h/a%20b?b=2&a=%2f&c&&a=1&%zz=%g", &url));
  std::string names;
  const std::string canonical = s3::CanonicalRequest(
      "PUT", url, {{"X-B", "  two   words "}, {"Host", "h"}, {"x-b", "second"}},
      "HASH", &names);
  EXPECT_EQ(names, "host;x-b");
  EXPECT_EQ(canonical,
            "PUT\n/a%20b\n%25zz=%25g&a=%2F&a=1&b=2&c=\nhost:h\nx-b:two "
            "words,second\n\n"
            "host;x-b\nHASH");
}

TEST(SignatureV4Test, SessionTokenIsSentAndSigned) {
  HttpRequest request{"GET", "http://h/b/k", {{"host", "h"}}, ""};
  s3::SignRequest({"AK", "SK", "TOKEN"}, "eu-west-1", kExampleTime,
                  s3::kEmptyPayloadHash, &request);
  const HttpResponse view{0, request.headers, ""};
  ASSERT_NE(view.FindHeader("x-amz-security-token"), nullptr);
  EXPECT_EQ(*view.FindHeader("x-amz-security-token"), "TOKEN");
  s3::Authorization auth;
  ASSERT_TRUE(s3::ParseAuthorization(*view.FindHeader("authorization"), &auth));
  EXPECT_EQ(auth.access_key_id, "AK");
  EXPECT_EQ(auth.date, "20130524");
  EXPECT_EQ(auth.region, "eu-west-1");
  EXPECT_EQ(auth.service, "s3");
  EXPECT_EQ(auth.signed_headers,
            (std::vector<std::string>{"host", "x-amz-content-sha256",
                                      "x-amz-date", "x-amz-security-token"}));
  EXPECT_EQ(auth.signature.size(), 64u);
}

TEST(SignatureV4Test, MalformedAuthorizationIsRefused) {
  s3::Authorization auth;
  for (const char* bad : {
           "",
           "AWS4-HMAC-SHA256",
           "AWS4-HMAC-SHA1 Credential=a/b/c/s3/aws4_request, "
           "SignedHeaders=host, Signature=ab",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3/other, SignedHeaders=host, "
           "Signature=ab",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3, SignedHeaders=host, "
           "Signature=ab",
           "AWS4-HMAC-SHA256 Credential=/b/c/s3/aws4_request, "
           "SignedHeaders=host, Signature=ab",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3/aws4_request, "
           "Signature=ab",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3/aws4_request, "
           "SignedHeaders=host, Signature=",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3/aws4_request, "
           "SignedHeaders=host, Signature=ab, Extra=1",
           "AWS4-HMAC-SHA256 Credential=a/b/c/s3/aws4_request, Oops",
       }) {
    EXPECT_FALSE(s3::ParseAuthorization(bad, &auth)) << bad;
  }
}

// --------------------------------------------------------------------- XML

TEST(XmlTest, ParsesElementsTextAndEntities) {
  s3::XmlElement root;
  ASSERT_OK(s3::ParseXml(
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!-- c -->\n"
      "<s3:Root xmlns:s3=\"urn:x\" a='1'>\n"
      "  <A>a &amp; b &lt;c&gt; &quot;d&quot; &apos;e&apos;</A>"
      "<B/><B x=\"&lt;\"></B><C><![CDATA[<raw>&amp;]]>&#65;&#x42;&#x65E5;"
      "&#128512;</C><?pi x?><!-- inside --></s3:Root>\n<!-- after -->",
      &root));
  EXPECT_EQ(root.name, "Root");
  ASSERT_EQ(root.children.size(), 4u);
  EXPECT_EQ(root.Child("A")->text, "a & b <c> \"d\" 'e'");
  EXPECT_EQ(root.children[1].name, "B");
  EXPECT_EQ(root.children[2].name, "B");
  EXPECT_EQ(root.Child("C")->text, "<raw>&amp;AB\xe6\x97\xa5\xf0\x9f\x98\x80");
  EXPECT_EQ(root.Child("D"), nullptr);
}

TEST(XmlTest, MalformedDocumentsAreCorruption) {
  std::string deep;
  for (size_t i = 0; i <= s3::kMaxXmlDepth; ++i) {
    deep += "<a>";
  }
  for (size_t i = 0; i <= s3::kMaxXmlDepth; ++i) {
    deep += "</a>";
  }
  for (const std::string& bad : std::vector<std::string>{"",
                                                         "text",
                                                         "<a>",
                                                         "<a></b>",
                                                         "<a><b></a></b>",
                                                         "<a></a><b></b>",
                                                         "<a></a>trailing",
                                                         "<a x></a>",
                                                         "<a x=1></a>",
                                                         "<a x=\"1></a>",
                                                         "<!DOCTYPE a><a></a>",
                                                         "<a><!DOCTYPE b></a>",
                                                         "<a>&unknown;</a>",
                                                         "<a>&amp</a>",
                                                         "<a>&#;</a>",
                                                         "<a>&#x;</a>",
                                                         "<a>&#0;</a>",
                                                         "<a>&#xD800;</a>",
                                                         "<a>&#x110000;</a>",
                                                         "<a>&#12a;</a>",
                                                         "<a><!-- </a>",
                                                         "<a><![CDATA[x</a>",
                                                         "<!-- x",
                                                         "<? x",
                                                         "<a><? x</a>",
                                                         "< a></a>",
                                                         "<:></:>",
                                                         "<a></ a>",
                                                         deep}) {
    s3::XmlElement root;
    EXPECT_CORRUPTION(s3::ParseXml(bad, &root)) << bad;
    EXPECT_EQ(root.name, "") << bad;
  }
}

TEST(XmlTest, EscapeRoundTrips) {
  const std::string text = "a&b<c>d\"e'f \xe6\x97\xa5";
  EXPECT_EQ(s3::XmlEscape(text),
            "a&amp;b&lt;c&gt;d&quot;e&apos;f \xe6\x97\xa5");
  s3::XmlElement root;
  ASSERT_OK(s3::ParseXml("<k>" + s3::XmlEscape(text) + "</k>", &root));
  EXPECT_EQ(root.text, text);
}

TEST(S3XmlTest, ErrorDocument) {
  s3::S3Error error;
  ASSERT_TRUE(s3::ParseErrorDocument(
      "<?xml version=\"1.0\"?><Error><Code>NoSuchKey</Code><Message>The key "
      "&amp; more</Message><Key>k</Key></Error>",
      &error));
  EXPECT_EQ(error.code, "NoSuchKey");
  EXPECT_EQ(error.message, "The key & more");
  EXPECT_FALSE(s3::ParseErrorDocument("", &error));
  EXPECT_FALSE(s3::ParseErrorDocument("<Other/>", &error));
  EXPECT_FALSE(s3::ParseErrorDocument("<Error>", &error));
  EXPECT_EQ(error.code, "");
  ASSERT_TRUE(s3::ParseErrorDocument("<Error/>", &error));
  EXPECT_EQ(error.code, "");
}

TEST(S3XmlTest, ListObjectsV2Page) {
  s3::ListPage page;
  ASSERT_OK(s3::ParseListObjectsV2(
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
      "<Name>b</Name><Prefix>p%2F</Prefix><KeyCount>2</KeyCount>"
      "<EncodingType>url</EncodingType><IsTruncated>true</IsTruncated>"
      "<Contents><Key>p/a+b%2Bc</Key><Size>0</Size><ETag>&quot;x&quot;</ETag>"
      "</Contents><Contents><Key>p/%E6%97%A5</Key>"
      "<Size>18446744073709551615</Size></Contents>"
      "<NextContinuationToken>tok/en=</NextContinuationToken>"
      "</ListBucketResult>",
      &page));
  EXPECT_EQ(page.objects, (std::vector<ObjectInfo>{
                              {"p/a b+c", 0}, {"p/\xe6\x97\xa5", UINT64_MAX}}));
  EXPECT_TRUE(page.truncated);
  EXPECT_EQ(page.next_continuation_token, "tok/en=");

  // Without EncodingType the keys are as they are.
  ASSERT_OK(s3::ParseListObjectsV2(
      "<ListBucketResult><Contents><Key>a+b%41 &amp;</Key><Size>3</Size>"
      "</Contents><IsTruncated>false</IsTruncated></ListBucketResult>",
      &page));
  EXPECT_EQ(page.objects, (std::vector<ObjectInfo>{{"a+b%41 &", 3}}));
  EXPECT_FALSE(page.truncated);

  ASSERT_OK(s3::ParseListObjectsV2("<ListBucketResult/>", &page));
  EXPECT_TRUE(page.objects.empty());
}

TEST(S3XmlTest, ListObjectsV2RefusesWhatItCannotTrust) {
  for (const char* bad : {
           "<Error><Code>x</Code></Error>",
           "<ListBucketResult><Contents><Size>1</Size></Contents>"
           "</ListBucketResult>",
           "<ListBucketResult><Contents><Key>k</Key></Contents>"
           "</ListBucketResult>",
           "<ListBucketResult><Contents><Key>k</Key><Size>-1</Size>"
           "</Contents></ListBucketResult>",
           "<ListBucketResult><Contents><Key>k</Key><Size>18446744073709551616"
           "</Size></Contents></ListBucketResult>",
           "<ListBucketResult><Contents><Key>k</Key><Size></Size></Contents>"
           "</ListBucketResult>",
           "<ListBucketResult><Contents><Key></Key><Size>1</Size></Contents>"
           "</ListBucketResult>",
           "<ListBucketResult><Contents><Key>a&#10;b</Key><Size>1</Size>"
           "</Contents></ListBucketResult>",
           "<ListBucketResult><EncodingType>url</EncodingType><Contents>"
           "<Key>%ff</Key><Size>1</Size></Contents></ListBucketResult>",
           "<ListBucketResult><EncodingType>url</EncodingType><Contents>"
           "<Key>%zz</Key><Size>1</Size></Contents></ListBucketResult>",
           "<ListBucketResult><IsTruncated>yes</IsTruncated>"
           "</ListBucketResult>",
           "<ListBucketResult><IsTruncated>true</IsTruncated>"
           "</ListBucketResult>",
           "<ListBucketResult>",
       }) {
    s3::ListPage page;
    page.truncated = true;
    EXPECT_CORRUPTION(s3::ParseListObjectsV2(bad, &page)) << bad;
    EXPECT_TRUE(page.objects.empty());
    EXPECT_FALSE(page.truncated);
  }
}

TEST(S3XmlTest, InitiateMultipartUpload) {
  std::string id = "stale";
  ASSERT_OK(s3::ParseInitiateMultipartUpload(
      "<InitiateMultipartUploadResult><Bucket>b</Bucket><Key>k</Key>"
      "<UploadId>abc&amp;1</UploadId></InitiateMultipartUploadResult>",
      &id));
  EXPECT_EQ(id, "abc&1");
  for (const char* bad : {"", "<InitiateMultipartUploadResult/>",
                          "<InitiateMultipartUploadResult><UploadId></UploadId>"
                          "</InitiateMultipartUploadResult>",
                          "<Other><UploadId>x</UploadId></Other>"}) {
    EXPECT_CORRUPTION(s3::ParseInitiateMultipartUpload(bad, &id)) << bad;
    EXPECT_EQ(id, "");
  }
}

TEST(S3XmlTest, CompleteMultipartUploadBodyListsThePartsInOrder) {
  EXPECT_EQ(s3::CompleteMultipartUploadBody({"\"a\"", "b&"}),
            "<CompleteMultipartUpload>"
            "<Part><PartNumber>1</PartNumber><ETag>&quot;a&quot;</ETag></Part>"
            "<Part><PartNumber>2</PartNumber><ETag>b&amp;</ETag></Part>"
            "</CompleteMultipartUpload>");
}

}  // namespace
}  // namespace lsm
