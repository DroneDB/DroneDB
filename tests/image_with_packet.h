/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#ifndef IMAGE_WITH_PACKET_H
#define IMAGE_WITH_PACKET_H

// Small image files with an XMP packet that the test gives, built in code so that a test can put a
// damaged packet in a JPEG, a TIFF, a PNG or a WebP without a file of a customer. The packet is
// stored as it is given: the bytes are not checked.

#include <array>
#include <cstdint>
#include <string>

namespace ddb::testimage
{
    inline const std::string kJpegXmpId = std::string("http://ns.adobe.com/xap/1.0/") + '\0';
    inline const std::string kPngXmpKeyword = "XML:com.adobe.xmp";

    inline void putBigEndian(std::string &out, uint32_t value, int bytes)
    {
        for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8)
            out += static_cast<char>((value >> shift) & 0xFF);
    }

    inline void putLittleEndian(std::string &out, uint32_t value, int bytes)
    {
        for (int i = 0; i < bytes; i++)
            out += static_cast<char>((value >> (8 * i)) & 0xFF);
    }

    // `jpeg` (a whole JPEG file) with the packet in an APP1 segment right after the start of image
    inline std::string jpegWithPacket(const std::string &jpeg, const std::string &packet)
    {
        std::string segment = kJpegXmpId + packet;
        std::string out = jpeg.substr(0, 2);
        out += "\xFF\xE1";
        putBigEndian(out, static_cast<uint32_t>(segment.size() + 2), 2);
        return out + segment + jpeg.substr(2);
    }

    // A little endian TIFF of 4 x 4 pixels whose third tag, XMLPacket (700), is the packet
    inline std::string tiffWithPacket(const std::string &packet)
    {
        std::string out = std::string("II") + '\x2A' + '\0';
        putLittleEndian(out, 8, 4); // the IFD
        putLittleEndian(out, 3, 2); // three entries
        for (const uint32_t tag : {256U, 257U}) // ImageWidth, ImageLength: Short, 1, 4
        {
            putLittleEndian(out, tag, 2);
            putLittleEndian(out, 3, 2);
            putLittleEndian(out, 1, 4);
            putLittleEndian(out, 4, 4);
        }
        putLittleEndian(out, 700, 2); // XMLPacket: Byte, n, offset
        putLittleEndian(out, 1, 2);
        putLittleEndian(out, static_cast<uint32_t>(packet.size()), 4);
        putLittleEndian(out, 8 + 2 + 3 * 12 + 4, 4);
        putLittleEndian(out, 0, 4); // no next IFD
        return out + packet;
    }

    inline uint32_t crc32Of(const std::string &bytes)
    {
        static const auto table = [] {
            std::array<uint32_t, 256> t{};
            for (uint32_t n = 0; n < 256; n++)
            {
                uint32_t c = n;
                for (int k = 0; k < 8; k++)
                    c = (c & 1) ? 0xEDB88320U ^ (c >> 1) : c >> 1;
                t[n] = c;
            }
            return t;
        }();
        uint32_t crc = 0xFFFFFFFFU;
        for (const char c : bytes)
            crc = table[(crc ^ static_cast<uint8_t>(c)) & 0xFF] ^ (crc >> 8);
        return crc ^ 0xFFFFFFFFU;
    }

    inline std::string pngChunk(const std::string &type, const std::string &data)
    {
        std::string out;
        putBigEndian(out, static_cast<uint32_t>(data.size()), 4);
        out += type + data;
        putBigEndian(out, crc32Of(type + data), 4);
        return out;
    }

    // A PNG of 1 x 1 pixel (grey) with the packet in an uncompressed iTXt chunk
    inline std::string pngWithPacket(const std::string &packet)
    {
        std::string header;
        putBigEndian(header, 1, 4);
        putBigEndian(header, 1, 4);
        header += std::string("\x08\x00\x00\x00\x00", 5);
        // One scanline (filter 0, one pixel) in a stored deflate block
        const std::string pixels = std::string("\x78\x01\x01\x02\x00\xFD\xFF\x00\x00\x00\x02\x00\x01", 13);
        const std::string text = kPngXmpKeyword + std::string(5, '\0') + packet;
        return std::string("\x89PNG\r\n\x1A\n", 8) + pngChunk("IHDR", header) + pngChunk("iTXt", text) +
               pngChunk("IDAT", pixels) + pngChunk("IEND", "");
    }

    // A WebP file of 1 x 1 pixel (extended format) with the packet in its XMP chunk
    inline std::string webpWithPacket(const std::string &packet)
    {
        std::string canvas = std::string("\x04\x00\x00\x00", 4); // flags: XMP
        putLittleEndian(canvas, 0, 3);                            // width - 1
        putLittleEndian(canvas, 0, 3);                            // height - 1
        const auto chunk = [](const std::string &fourcc, const std::string &data) {
            std::string out = fourcc;
            putLittleEndian(out, static_cast<uint32_t>(data.size()), 4);
            out += data;
            if (data.size() % 2)
                out += '\0';
            return out;
        };
        // A lossless image of 1 x 1 pixel
        const std::string image("\x2F\x00\x00\x00\x00\x10\x07\x10\x11\x11\x88\x88\xFE\x07\x00", 15);
        const std::string body = "WEBP" + chunk("VP8X", canvas) + chunk("VP8L", image) + chunk("XMP ", packet);
        std::string out = "RIFF";
        putLittleEndian(out, static_cast<uint32_t>(body.size()), 4);
        return out + body;
    }

    // The packet that Adobe's rules give: the description gets the attributes and the body that are
    // given, `declarations` are the xmlns of the namespaces they use
    inline std::string xmpPacket(const std::string &declarations, const std::string &attributes,
                                 const std::string &body)
    {
        return std::string("<?xpacket begin=\"\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n"
                           "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">\n"
                           "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
                           "<rdf:Description rdf:about=\"\"") +
               declarations + attributes + ">\n" + body +
               "</rdf:Description>\n</rdf:RDF>\n</x:xmpmeta>\n<?xpacket end=\"w\"?>";
    }
}

#endif // IMAGE_WITH_PACKET_H
