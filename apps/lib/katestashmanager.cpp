/* This file is part of the KDE project
   SPDX-FileCopyrightText: 2021 Méven Car <meven.car@kdemail.net>

   SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "katestashmanager.h"
#include "kateapp.h"
#include "katedebug.h"

#include <KTextEditor/Editor>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUrl>

// the stash directory of a session is named after its session file
static QString stashPath(const QString &sessionFile)
{
    const QString appDataPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return QStringLiteral("%1/stash/%2").arg(appDataPath, QFileInfo(sessionFile).fileName());
}

void KateStashManager::clearStashForSession(const KateSession::Ptr &session)
{
    // we should avoid to kill stuff for these, they can't be stashed
    if (session->isAnonymous() || session->file().isEmpty()) {
        return;
    }

    QDir(stashPath(session->file())).removeRecursively();
}

void KateStashManager::moveStashForSession(const KateSession::Ptr &session, const QString &oldSessionFile)
{
    if (session->isAnonymous() || session->file().isEmpty() || oldSessionFile.isEmpty()) {
        return;
    }

    const QString oldPath = stashPath(oldSessionFile);
    const QString newPath = stashPath(session->file());
    if (oldPath == newPath || !QDir(oldPath).exists()) {
        return;
    }

    // a left over stash of an older session with the new name is of no use
    QDir(newPath).removeRecursively();
    if (!QDir().rename(oldPath, newPath)) {
        qCWarning(LOG_KATE, "Could not move the stash %ls to %ls", qUtf16Printable(oldPath), qUtf16Printable(newPath));
        return;
    }

    // the session refers to the stash files with their absolute path
    KConfig *config = session->config();
    const auto groups = config->groupList();
    for (const auto &group : groups) {
        KConfigGroup cg(config, group);
        const QString stashedFile = cg.readEntry("stashedFile");
        if (stashedFile.startsWith(oldPath + u'/')) {
            cg.writeEntry("stashedFile", QString(newPath + stashedFile.mid(oldPath.size())));
        }
    }
}

void KateStashManager::stashDocuments(KConfig *config, std::span<KTextEditor::Document *const> documents)
{
    if (!canStash()) {
        return;
    }
    qCDebug(LOG_KATE, "%s", __func__);

    // prepare stash directory, create it recursively if needed
    const QString path = stashPath(KateApp::self()->sessionManager()->activeSession()->file());
    QDir().mkpath(path);

    // forget documents that are gone
    std::erase_if(m_stashedDocuments, [](const auto &stashed) {
        return !stashed.second.doc;
    });

    std::erase_if(m_unrestoredStashes, [](const auto &unrestored) {
        return !unrestored.second.doc;
    });

    // the stash files that are still in use, all others are removed below
    QStringList usedFiles;
    bool writeFailed = false;

    // rename stashes that could not be restored, "Document %1" is overwritten or removed below
    int unrestoredNumber = 0;
    for (auto &entry : m_unrestoredStashes) {
        QString &file = entry.second.file;
        if (!QFile::exists(file)) {
            // the session, and with it the stash directory, may have been renamed
            file = path + QStringLiteral("/") + QFileInfo(file).fileName();
        }
        const QFileInfo info(file);
        const bool inStashDir = info.absolutePath() == QFileInfo(path).absoluteFilePath();
        if (inStashDir && info.fileName().startsWith(QLatin1String("Unrestored "))) {
            continue;
        }
        QString target;
        do {
            target = path + QStringLiteral("/Unrestored %1").arg(unrestoredNumber++);
        } while (QFile::exists(target));
        // a file in another directory still belongs to the session it was copied from
        if (inStashDir ? QFile::rename(file, target) : QFile::copy(file, target)) {
            file = target;
        } else {
            // qt-logging-exception: this upstream file logs with LOG_KATE throughout
            qCWarning(LOG_KATE, "Could not rename stash file %ls", qUtf16Printable(file));
            usedFiles.push_back(info.fileName());
        }
    }

    for (int i = 0; i < (int)documents.size(); ++i) {
        auto doc = documents[i];
        const QString stashfileName = QStringLiteral("Document %1").arg(i);
        KConfigGroup cg(config, stashfileName);
        if (willStashDoc(doc)) {
            // Stash changes
            QString stashedFile = path + QStringLiteral("/") + stashfileName;

            // only write the content if it changed since it was stashed to this file
            const auto it = m_stashedDocuments.find(doc);
            const bool changed = it == m_stashedDocuments.end() || it->second.doc != doc || it->second.file != stashedFile
                || it->second.revision != doc->revision() || !QFile::exists(stashedFile);
            if (changed) {
                // if writing fails, an older stash of this document is better than none
                const bool hasOlderStash =
                    it != m_stashedDocuments.end() && it->second.doc == doc && it->second.file == stashedFile && QFile::exists(stashedFile);

                // always stash as UTF-8: the encoding of the document may lack characters of the unsaved text
                const QByteArray content = doc->text().toUtf8();
                QSaveFile file(stashedFile);
                if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size() || !file.commit()) {
                    qCWarning(LOG_KATE, "Could not write to stash file %ls", qUtf16Printable(stashedFile));
                    writeFailed = true;
                    if (!hasOlderStash) {
                        m_stashedDocuments.erase(doc);
                        cg.deleteEntry("stashedFile");
                        cg.deleteEntry("checksum");
                        continue;
                    }
                } else {
                    // the file belongs to this document now
                    std::erase_if(m_stashedDocuments, [&stashedFile](const auto &stashed) {
                        return stashed.second.file == stashedFile;
                    });
                    m_stashedDocuments[doc] = {.doc = doc, .file = stashedFile, .revision = doc->revision()};
                }
            }

            // write stash metadata to config
            cg.writeEntry("stashedFile", stashedFile);
            if (doc->url().isValid()) {
                // save checksum for already-saved documents
                cg.writeEntry("checksum", doc->checksum().toHex());
            }
            usedFiles.push_back(stashfileName);
        } else if (const auto it = m_unrestoredStashes.find(doc); it != m_unrestoredStashes.end() && QFile::exists(it->second.file)) {
            // try again on the next restore, the file may be back then
            cg.writeEntry("stashedFile", it->second.file);
            cg.writeEntry("checksum", it->second.checksum);
        } else {
            // not stashed (anymore): the session must not refer to an old stash file
            cg.deleteEntry("stashedFile");
            cg.deleteEntry("checksum");
        }
    }

    // an older stash may be the only copy of a document that could not be written
    if (writeFailed) {
        return;
    }

    // remove the stash files of documents that were closed, saved or moved meanwhile, but no unrestored ones
    QDir stashDir(path);
    const auto files = stashDir.entryList({QStringLiteral("Document *")}, QDir::Files);
    for (const auto &file : files) {
        if (!usedFiles.contains(file)) {
            stashDir.remove(file);
        }
    }
}

bool KateStashManager::willStashDoc(KTextEditor::Document *doc) const
{
    Q_ASSERT(canStash());

    if (doc->isEmpty()) {
        return false;
    }
    if (doc->url().isEmpty()) {
        return stashNewUnsavedFiles;
    }
    if (doc->isModified() && doc->url().isLocalFile()) {
        const QString path = doc->url().toLocalFile();
        if (path.startsWith(QDir::tempPath())) {
            return false; // inside tmp resource, do not stash
        }
        return stashUnsavedChanges;
    }
    return false;
}

bool KateStashManager::canStash() const
{
    const KateSession::Ptr activeSession = KateApp::self()->sessionManager()->activeSession();
    return activeSession && !activeSession->isAnonymous() && !activeSession->file().isEmpty();
}

void KateStashManager::popDocument(KTextEditor::Document *doc, const KConfigGroup &kconfig)
{
    if (!(kconfig.hasKey("stashedFile"))) {
        return;
    }
    qCDebug(LOG_KATE, "popping stashed document %ls", qUtf16Printable(doc->url().toString()));

    // read metadata
    const auto stashedFile = kconfig.readEntry("stashedFile");
    const auto url = QUrl(kconfig.readEntry("URL"));

    // the stash file is gone, keep the document as it is
    if (!QFile::exists(stashedFile)) {
        qCWarning(LOG_KATE, "Stash file %ls does not exist", qUtf16Printable(stashedFile));
        return;
    }

    bool restored = false;
    bool checksumOk = true;
    const QByteArray storedSum = kconfig.readEntry("checksum", QByteArray());
    if (url.isValid()) {
        // hex encoded, older versions stored the raw bytes of the SHA1
        const QByteArray sum = storedSum.size() == 40 ? QByteArray::fromHex(storedSum) : storedSum;
        checksumOk = sum == doc->checksum();
    }

    if (checksumOk) {
        // open file with stashed content
        // use dummy document to have proper line ending handling, see bug 489360
        std::unique_ptr<KTextEditor::Document> tmpDoc(KTextEditor::Editor::instance()->createDocument(nullptr));
        // the stash is always UTF-8, see stashDocuments
        tmpDoc->setEncoding(QStringLiteral("UTF-8"));
        restored = tmpDoc->openUrl(QUrl::fromLocalFile(stashedFile));
        if (restored) {
            doc->setText(tmpDoc->text());

            // clean stashed file
            if (!QFile::remove(stashedFile)) {
                // qt-logging-exception: this upstream file logs with LOG_KATE throughout
                qCWarning(LOG_KATE, "Could not remove stash file %ls", qUtf16Printable(stashedFile));
            }
        }
    }

    if (restored) {
        m_unrestoredStashes.erase(doc);
    } else {
        qCWarning(LOG_KATE, "Could not restore stash file %ls, it is kept", qUtf16Printable(stashedFile));
        m_unrestoredStashes[doc] = {.doc = doc, .file = stashedFile, .checksum = storedSum};
    }
}
