// Copyright (c) 2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_SHARETESTS_H
#define BITCOIN_QT_TEST_SHARETESTS_H

#include <QObject>
#include <QTest>

/** (BOB) The status bar posts and SHARE text (#57). */
class ShareTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void builtInDeck();
    void dealing();
    void expiry();
    void numbers();
};

#endif // BITCOIN_QT_TEST_SHARETESTS_H
