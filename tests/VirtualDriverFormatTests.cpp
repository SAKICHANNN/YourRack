// MS-PL. Verify the virtual driver's initial-format INF bytes using the real
// Windows serializer. No device, property store or registry is opened/written.
#include <windows.h>
#include <mmreg.h>
#include <propidl.h>
#include <propvarutil.h>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    if (argc != 3) { std::cerr << "Usage: format-check driver.inx report.json\n"; return 2; }
    std::ifstream file(argv[1]);
    if (!file) { std::cerr << "Cannot read INF source\n"; return 2; }
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    const std::regex entry(R"(HKR,EP\\0,%PKEY_OEMFormat%,0x00000001,([0-9a-fA-F,]+))");
    std::smatch matched;
    bool declaration = std::regex_search(text, matched, entry)
        && text.find("PKEY_OEMFormat=\"{E4870E26-3CC5-4CD2-BA46-CA0A9A70ED04},3\"") != std::string::npos;
    std::vector<BYTE> bytes;
    if (declaration)
    {
        const std::string encoded = matched[1];
        const std::regex octet("[0-9a-fA-F]{2}");
        for (std::sregex_iterator it(encoded.begin(), encoded.end(), octet), end; it != end; ++it)
            bytes.push_back(static_cast<BYTE>(std::stoul(it->str(), nullptr, 16)));
        declaration = encoded.size() == bytes.size() * 3 - 1;
    }
    WAVEFORMATEXTENSIBLE expected{};
    expected.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, 384000, 8, 32, 22};
    expected.Samples.wValidBitsPerSample = 32; expected.dwChannelMask = 3;
    expected.SubFormat = {3, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    PROPVARIANT value{}; value.vt = VT_BLOB;
    value.blob.cbSize = sizeof(expected); value.blob.pBlobData = reinterpret_cast<BYTE*>(&expected);
    SERIALIZEDPROPERTYVALUE* serialized = nullptr; ULONG size = 0;
    const HRESULT serializeResult = StgSerializePropVariant(&value, &serialized, &size);
    const bool equal = SUCCEEDED(serializeResult) && serialized && bytes.size() == size
        && std::equal(bytes.begin(), bytes.end(), reinterpret_cast<BYTE*>(serialized));
    PROPVARIANT decoded{};
    const HRESULT decodeResult = equal ? StgDeserializePropVariant(serialized, size, &decoded) : E_FAIL;
    const bool roundtrip = SUCCEEDED(decodeResult) && decoded.vt == VT_BLOB
        && decoded.blob.cbSize == sizeof(expected) && decoded.blob.pBlobData
        && std::equal(reinterpret_cast<BYTE*>(&expected), reinterpret_cast<BYTE*>(&expected) + sizeof(expected), decoded.blob.pBlobData);
    if (serialized) CoTaskMemFree(serialized);
    PropVariantClear(&decoded);
    const bool passed = declaration && equal && roundtrip;
    std::ofstream report(argv[2]);
    if (!report) { std::cerr << "Cannot create report\n"; return 2; }
    report << "{\"infDeclaration\":" << (declaration ? "true" : "false")
           << ",\"matchesWindowsSerializer\":" << (equal ? "true" : "false")
           << ",\"nativeDeserializeRoundtrip\":" << (roundtrip ? "true" : "false")
           << ",\"serializedBytes\":" << size << ",\"serializeHresult\":" << serializeResult
           << ",\"deserializeHresult\":" << decodeResult
           << ",\"passed\":" << (passed ? "true" : "false")
           << ",\"installed\":false,\"deviceOpened\":false,\"registryModified\":false}\n";
    std::cout << (passed ? "PASS" : "FAIL") << " initial shared format: native serialized and decoded float48 stereo32\n";
    return passed ? 0 : 1;
}
