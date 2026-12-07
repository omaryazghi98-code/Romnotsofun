import unittest
from tools.romsfun_scraper import parse_sitemap, extract_record, same_site_https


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


if __name__ == "__main__":
    unittest.main()
