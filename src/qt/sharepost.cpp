// Copyright (c) 2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/sharepost.h>

#include <random.h>

#include <QFile>
#include <QFontMetrics>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMap>
#include <QMouseEvent>
#include <QStringList>

#include <algorithm>

SharePostDeck::SharePostDeck(const QByteArray& json)
{
    const QJsonArray array = QJsonDocument::fromJson(json).array();
    for (const QJsonValue& value : array) {
        const QJsonObject obj = value.toObject();
        SharePost post;
        post.id = obj["id"].toInt();
        post.tag = obj["tag"].toString();
        post.text = obj["text"].toString();
        post.link = obj["link"].toString();
        post.until_height = obj["until_height"].toInt();
        bool good_link = post.link.startsWith("https://");
        const QJsonArray links = obj["links"].toArray();
        if (!links.isEmpty()) {
            good_link = true;
            QStringList lines;
            for (const QJsonValue& entry : links) {
                const QString url = entry.toObject()["url"].toString();
                if (!url.startsWith("https://")) good_link = false;
                lines << entry.toObject()["name"].toString() + ": " + url;
            }
            post.link = lines.join("\n");
        }
        if (post.id > 0 && !post.text.isEmpty() && good_link) m_posts.append(post);
    }
}

SharePostDeck SharePostDeck::BuiltIn()
{
    QFile file(":/share/posts");
    if (!file.open(QIODevice::ReadOnly)) return SharePostDeck(QByteArray());
    return SharePostDeck(file.readAll());
}

void SharePostDeck::refill(int height)
{
    m_deck.clear();
    for (const SharePost& post : m_posts) {
        if (!isExpired(post, height)) m_deck.append(post);
    }
    Shuffle(m_deck.begin(), m_deck.end(), FastRandomContext());
}

bool SharePostDeck::deal(int height, const QString& preferred_tag)
{
    m_deck.erase(std::remove_if(m_deck.begin(), m_deck.end(), [height](const SharePost& p) { return isExpired(p, height); }), m_deck.end());
    if (m_deck.isEmpty()) refill(height);
    if (m_deck.isEmpty()) {
        m_current = SharePost();
        return false;
    }

    const QString last_tag = m_current.tag;
    const int last_id = m_current.id;
    int pick = -1;
    // When one kind makes up half or more of what is left it has to go now, or the deck would
    // end in a run of it.
    {
        QMap<QString, int> left;
        for (const SharePost& post : m_deck) ++left[post.tag];
        for (auto it = left.constBegin(); it != left.constEnd(); ++it) {
            if (it.key() == last_tag || 2 * it.value() < m_deck.size()) continue;
            for (int i = 0; i < m_deck.size() && pick < 0; ++i) {
                if (m_deck[i].tag == it.key()) pick = i;
            }
        }
    }
    // Otherwise, half the time, the kind that suits this tab (unless it was just shown).
    if (pick < 0 && !preferred_tag.isEmpty() && preferred_tag != last_tag && FastRandomContext().randbool()) {
        for (int i = 0; i < m_deck.size() && pick < 0; ++i) {
            if (m_deck[i].tag == preferred_tag) pick = i;
        }
    }
    // Otherwise any kind other than the last one.
    for (int i = 0; i < m_deck.size() && pick < 0; ++i) {
        if (m_deck[i].tag != last_tag) pick = i;
    }
    // Only one kind left: still never the same post twice in a row.
    for (int i = 0; i < m_deck.size() && pick < 0; ++i) {
        if (m_deck[i].id != last_id) pick = i;
    }
    if (pick < 0) pick = 0;
    m_current = m_deck.takeAt(pick);
    return true;
}

QString SharePostDeck::line(const SharePost& post, int height)
{
    // Fixed English number format: the posts are English and get pasted in public.
    const QLocale c(QLocale::English, QLocale::UnitedStates);
    QString text = post.text;
    text.replace("{height}", c.toString(height));
    text.replace("{togo}", c.toString(std::max(0, post.until_height - height)));
    return text;
}

QString SharePostDeck::clipboardText(const SharePost& post, int height)
{
    // Named links go on lines of their own
    return line(post, height) + (post.link.startsWith("https://") ? " " : "\n") + post.link;
}

ElidedClickLabel::ElidedClickLabel(QWidget* parent) : QLabel(parent)
{
    setTextFormat(Qt::PlainText);
    setAlignment(Qt::AlignCenter);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    setCursor(Qt::PointingHandCursor);
}

void ElidedClickLabel::setFullText(const QString& text)
{
    m_full_text = text;
    updateElision();
}

QSize ElidedClickLabel::minimumSizeHint() const
{
    return QSize(0, QLabel::minimumSizeHint().height());
}

void ElidedClickLabel::updateElision()
{
    const QString shown = fontMetrics().elidedText(m_full_text, Qt::ElideRight, contentsRect().width());
    if (shown != text()) setText(shown);
}

void ElidedClickLabel::resizeEvent(QResizeEvent* event)
{
    QLabel::resizeEvent(event);
    updateElision();
}

void ElidedClickLabel::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && rect().contains(event->pos())) Q_EMIT clicked();
}
