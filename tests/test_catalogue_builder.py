import tempfile
import unittest
from pathlib import Path
from tools.catalogue_builder import normalize_source_url, records_from_url_list, record_from_html

class CatalogueBuilderTests(unittest.TestCase):
    def test_normalize_rejects_other_hosts(self):
        self.assertIsNone(normalize_source_url("https://example.com/game"))
        self.assertEqual(normalize_source_url("http://www.romsfun.com/game?id=1#top"), "https://romsfun.com/game/")

    def test_normalize_keeps_html_extension(self):
        self.assertEqual(
            normalize_source_url("https://romsfun.com/roms/playstation-2/game.html"),
            "https://romsfun.com/roms/playstation-2/game.html",
        )

    def test_url_list_is_metadata_only(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "links.txt"
            source.write_text("# links\nhttps://romsfun.com/example-game/\n", encoding="utf-8")
            records = records_from_url_list(source, "PS5", "USA")
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0]["title"], "Example Game")
        self.assertFalse(records[0]["ownership_verified"])
        self.assertNotIn("url", records[0])

    def test_saved_html_extracts_metadata(self):
        html = """<html><head>
        <link rel="canonical" href="https://romsfun.com/sample-game/">
        <meta property="og:title" content="Sample Game | RomsFun">
        <meta property="og:image" content="https://images.example/cover.jpg">
        <meta name="description" content="A sample description">
        <script type="application/ld+json">{"@type":"VideoGame","datePublished":"2024-01-01","genre":"Action","publisher":{"name":"Studio"}}</script>
        </head><body></body></html>"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "page.html"
            source.write_text(html, encoding="utf-8")
            record = record_from_html(source, None, None)
        self.assertEqual(record["title"], "Sample Game")
        self.assertEqual(record["cover"], "https://images.example/cover.jpg")
        self.assertEqual(record["genre"], "Action")
        self.assertEqual(record["publisher"], "Studio")
        self.assertEqual(record["release_date"], "2024-01-01")
        self.assertNotIn("url", record)

if __name__ == "__main__":
    unittest.main()
