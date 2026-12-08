import json
import unittest
from tools.romsfun_scraper import (
    build_document,
    download_page_url,
    encode_document,
    extract_record,
    fit_records,
    parse_rom_item,
    parse_sitemap,
    same_site_https,
)


class RomsFunScraperTests(unittest.TestCase):
    def test_sitemap_urlset(self):
        xml = b'<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>https://romsfun.com/game-a/</loc></url><url><loc>https://example.org/x</loc></url></urlset>'
        kind, urls = parse_sitemap(xml)
        self.assertEqual(kind, "urlset")
        self.assertEqual(urls, ["https://romsfun.com/game-a/"])

    def test_sitemap_index(self):
        xml = b'<sitemapindex><sitemap><loc>https://romsfun.com/sitemap-games.xml</loc></sitemap></sitemapindex>'
        kind, urls = parse_sitemap(xml)
        self.assertEqual(kind, "sitemapindex")
        self.assertEqual(urls, ["https://romsfun.com/sitemap-games.xml"])

    def test_refuse_other_domains_and_http(self):
        self.assertFalse(same_site_https("https://example.org/sitemap.xml"))
        self.assertFalse(same_site_https("http://romsfun.com/sitemap.xml"))

    def test_extracts_metadata_not_download_link(self):
        html = b'''<html><head>
        <link rel="canonical" href="https://romsfun.com/sample-game/">
        <meta property="og:title" content="Sample Game | RomsFun">
        <meta property="og:image" content="https://romsfun.com/covers/sample.jpg">
        <meta name="description" content="Example game metadata">
        <script type="application/ld+json">{"@type":"VideoGame","datePublished":"2024-01-01","genre":"Action"}</script>
        </head></html>'''
        record = extract_record("https://romsfun.com/sample-game/", html)
        self.assertEqual(record["title"], "Sample Game")
        self.assertEqual(record["genre"], "Action")
        self.assertFalse(record["ownership_verified"])
        self.assertNotIn("url", record)
        self.assertNotIn("download_url", record)
        self.assertEqual(record["source_url"], "https://romsfun.com/sample-game/")

    def test_api_record_maps_metadata_only(self):
        item = {
            "id": 1,
            "date": "2026-12-02T15:47:39",
            "slug": "sample-game",
            "link": "https://romsfun.com/roms/playstation-2/sample-game.html",
            "title": {"rendered": "Sample &#8211; Game"},
            "content": {"rendered": "<p>Great game. <a href='https://mega.nz/file/x'>Download</a></p>"},
            "featured_media": 42,
            "console": [8],
            "type": [7399],
            "class_list": [
                "post-1", "rom", "type-rom", "console-playstation-2",
                "genre-role-playing-rpg", "dev-racjin", "pub-square-enix", "type-hack",
            ],
        }
        record = parse_rom_item(
            item,
            covers={42: "https://romsfun.com/wp-content/uploads/sample.jpg"},
            consoles={8: "PS2"},
        )
        self.assertEqual(record["title"], "Sample \u2013 Game")
        self.assertEqual(record["platform"], "PS2")
        self.assertEqual(record["genre"], "Role Playing RPG")
        self.assertEqual(record["developer"], "Racjin")
        self.assertEqual(record["publisher"], "Square Enix")
        self.assertEqual(record["cover"], "https://romsfun.com/wp-content/uploads/sample.jpg")
        self.assertEqual(record["edition"], "Hack")
        self.assertFalse(record["ownership_verified"])
        self.assertNotIn("url", record)
        self.assertNotIn("download_url", record)
        self.assertNotIn("mega.nz", json.dumps(record))
        self.assertEqual(
            record["source_url"],
            "https://romsfun.com/roms/playstation-2/sample-game.html",
        )

    def test_api_record_rejects_foreign_and_untitled(self):
        self.assertIsNone(parse_rom_item({"link": "https://example.org/x", "title": {"rendered": "X"}}))
        self.assertIsNone(parse_rom_item({
            "link": "https://romsfun.com/roms/ps2/x.html", "title": {"rendered": ""}
        }))

    def test_listing_page_yields_stable_download_page_url(self):
        html = b'''<html><body>
        <a href="/download/sample-game-6-48404/4?e=1796562111&amp;s=token">Download</a>
        <a href="https://sto.romsfast.com/PSX/Sample%20Game.zip?e=1&amp;s=abc">mirror</a>
        </body></html>'''
        url = download_page_url(html)
        self.assertEqual(url, "https://romsfun.com/download/sample-game-6-48404/4")
        self.assertNotIn("e=", url)
        self.assertNotIn("romsfast", url)

    def test_download_page_skips_foreign_links(self):
        html = (
            b'<a href="https://example.org/download/x/1">x</a>'
            b'<a href="/download/real-game-1/1">y</a>'
        )
        self.assertEqual(download_page_url(html),
                         "https://romsfun.com/download/real-game-1/1")

    def test_download_page_absent(self):
        self.assertIsNone(download_page_url(b"<html><body>nothing</body></html>"))

    def test_download_page_rejects_challenge(self):
        with self.assertRaises(PermissionError):
            download_page_url(b"<html><title>Just a moment...</title></html>")

    def test_fit_records_measures_pretty_printed_output(self):
        records = [{"title": "X" * 200, "id": index} for index in range(40)]
        kept, dropped = fit_records(records, 5000)
        self.assertGreater(len(kept), 0)
        self.assertLess(len(kept), len(records))
        self.assertEqual(dropped, len(records) - len(kept))
        self.assertLessEqual(len(encode_document(build_document(kept))), 5000)
        self.assertEqual([record["id"] for record in kept], list(range(len(kept))))


if __name__ == "__main__":
    unittest.main()
