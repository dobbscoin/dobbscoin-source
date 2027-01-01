// Copyright (c) 2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_SHAREPOST_H
#define BITCOIN_QT_SHAREPOST_H

#include <QLabel>
#include <QList>
#include <QString>

/** (BOB) One line of dogma for the status bar, plus the link SHARE adds to it (#57). */
struct SharePost {
    int id{0};
    QString tag;
    QString text; //!< may hold {height} (current block) and {togo} (blocks left until until_height)
    QString link; //!< one link, or "name: link" lines when the post has several
    int until_height{0}; //!< 0 = never expires, else the post is dropped at this height
};

/**
 * (BOB) A shuffled deck of posts. Every post shows once before any repeats, two of the same
 * kind never follow each other while another kind is left, and the kind that suits the tab
 * being shown is preferred about half the time. Ships inside the wallet; no network use.
 */
class SharePostDeck
{
public:
    explicit SharePostDeck(const QByteArray& json);
    /** The deck compiled into the wallet. */
    static SharePostDeck BuiltIn();

    /** Deal the next post. False if there is nothing to show. */
    bool deal(int height, const QString& preferred_tag = QString());
    bool valid() const { return m_current.id != 0; }
    /** True once the post on show has passed its end height. */
    bool expired(int height) const { return isExpired(m_current, height); }
    const SharePost& current() const { return m_current; }

    /** The line for the status bar, numbers filled in. */
    QString line(int height) const { return line(m_current, height); }
    /** Line and link, as put on the clipboard. */
    QString clipboardText(int height) const { return clipboardText(m_current, height); }
    static QString line(const SharePost& post, int height);
    static QString clipboardText(const SharePost& post, int height);

    int size() const { return m_posts.size(); }
    const QList<SharePost>& posts() const { return m_posts; }
    static bool isExpired(const SharePost& post, int height) { return post.until_height > 0 && height >= post.until_height; }

private:
    QList<SharePost> m_posts;
    QList<SharePost> m_deck;
    SharePost m_current;

    void refill(int height);
};

/** (BOB) Centered one-line label that cuts off with an ellipsis instead of widening the window. */
class ElidedClickLabel : public QLabel
{
    Q_OBJECT

public:
    explicit ElidedClickLabel(QWidget* parent = nullptr);
    void setFullText(const QString& text);
    QString fullText() const { return m_full_text; }
    QSize minimumSizeHint() const override;

Q_SIGNALS:
    void clicked();

protected:
    void resizeEvent(QResizeEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    QString m_full_text;
    void updateElision();
};

#endif // BITCOIN_QT_SHAREPOST_H
