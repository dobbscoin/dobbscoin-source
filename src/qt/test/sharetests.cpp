// Copyright (c) 2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/sharetests.h>

#include <qt/sharepost.h>

#include <QSet>

void ShareTests::builtInDeck()
{
    const SharePostDeck deck = SharePostDeck::BuiltIn();
    QCOMPARE(deck.size(), 17);
    const QSet<QString> kinds{"dogma", "mining", "faucet", "wallet", "chain", "community"}; // each has a SHARE submenu
    QSet<int> ids;
    for (const SharePost& post : deck.posts()) {
        QVERIFY2(post.text.size() <= 90, qPrintable(post.text));
        QVERIFY2(kinds.contains(post.tag), qPrintable(post.tag));
        QVERIFY(!ids.contains(post.id));
        ids.insert(post.id);
        QVERIFY(!post.text.contains("{togo}") || post.until_height > 0);
    }
}

void ShareTests::dealing()
{
    SharePostDeck deck = SharePostDeck::BuiltIn();
    const int n = deck.size();
    for (int round = 0; round < 200; ++round) {
        // every post once before any repeats
        QSet<int> seen;
        int same_kind = 0;
        for (int i = 0; i < n; ++i) {
            const QString last_tag = deck.current().tag;
            const int last_id = deck.current().id;
            QVERIFY(deck.deal(1000, i % 3 ? "mining" : ""));
            QVERIFY(deck.current().id != last_id);
            QVERIFY(!seen.contains(deck.current().id));
            seen.insert(deck.current().id);
            if (deck.current().tag == last_tag) ++same_kind;
            QVERIFY(deck.clipboardText(1000).size() < 280);
        }
        QCOMPARE(seen.size(), n);
        QVERIFY2(same_kind <= 3, qPrintable(QString::number(same_kind)));
    }
    SharePostDeck empty{QByteArray("not json")};
    QVERIFY(!empty.deal(1));
    QVERIFY(!empty.valid());
}

void ShareTests::expiry()
{
    SharePostDeck deck(R"([{"id":1,"tag":"a","text":"{togo} left","link":"https://x.test","until_height":100},
                           {"id":2,"tag":"b","text":"plain","link":"https://x.test"},
                           {"id":3,"tag":"b","text":"bad link","link":"file:///etc/passwd"}])");
    QCOMPARE(deck.size(), 2);
    while (deck.current().id != 1) QVERIFY(deck.deal(99));
    QCOMPARE(deck.line(99), QString("1 left"));
    QVERIFY(!deck.expired(99));
    QVERIFY(deck.expired(100));
    for (int i = 0; i < 20; ++i) {
        QVERIFY(deck.deal(100));
        QCOMPARE(deck.current().id, 2);
    }
}

void ShareTests::numbers()
{
    SharePostDeck deck(R"([{"id":7,"tag":"chain","text":"Block {height}.","link":"https://x.test"}])");
    QVERIFY(deck.deal(1));
    QCOMPARE(deck.clipboardText(1975845), QString("Block 1,975,845. https://x.test"));

    // Several links: each named, on its own line; one bad link drops the post
    SharePostDeck two(R"([{"id":8,"tag":"community","text":"Two.","links":[{"name":"A","url":"https://a.test"},{"name":"B","url":"https://b.test"}]},
                          {"id":9,"tag":"community","text":"Bad.","links":[{"name":"A","url":"https://a.test"},{"name":"B","url":"file:///etc/passwd"}]}])");
    QCOMPARE(two.size(), 1);
    QVERIFY(two.deal(1));
    QCOMPARE(two.clipboardText(1), QString("Two.\nA: https://a.test\nB: https://b.test"));
}
