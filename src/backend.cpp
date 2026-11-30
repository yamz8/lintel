#include "backend.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QThread>
#include <QMutexLocker>
#include <QPdfDocument>
#include <QPdfDocumentRenderOptions>
#include <QRegularExpression>
#include <QtConcurrentRun>
#include <utility>

#include "compare.h"
#include "filepicker.h"

Backend::Backend(FilePicker *picker, QObject *parent)
    : QObject(parent), m_picker(picker), m_current(new QPdfDocument(this)), m_previous(new QPdfDocument(this)) {
    if (m_picker) {
        connect(m_picker, &FilePicker::openSelected, this, [this](const QUrl &url) {
            m_picking == Target::Current ? openFile(url) : openPreviousFile(url);
        });
        connect(m_picker, &FilePicker::failed, this, &Backend::setError);
    }
}

Backend::~Backend() {
    m_openGeneration = -1;
    m_open.waitForFinished();
    for (auto &open : m_retiredOpens)
        open.waitForFinished();
    // Deliver a load that finished as we quit, so its document is deleted.
    QCoreApplication::sendPostedEvents(this);
    stopScan();
    // Loader threads may still be rendering; wait for the last one.
    QMutexLocker locker(&m_lock);
}

void Backend::setSheet(int sheet) {
    sheet = qBound(0, sheet, qMax(0, sheetCount() - 1));
    if (sheet == m_sheet)
        return;
    m_sheet = sheet;
    emit sheetChanged();
}

void Backend::setMode(const QString &mode) {
    static const QStringList modes{"current", "previous", "overlay"};
    // Without an older revision there is only the current set to look at.
    const QString next = modes.contains(mode) && (mode == "current" || hasPrevious()) ? mode : "current";
    if (next == m_mode)
        return;
    m_mode = next;
    emit modeChanged();
}

QString Backend::sheetLabel(int sheet) const {
    if (sheet < 0 || sheet >= m_labels.size())
        return {};
    return m_labels.at(sheet).isEmpty() ? QString::number(sheet + 1) : m_labels.at(sheet);
}

QSizeF Backend::sizeOf(int sheet) const {
    return sheet >= 0 && sheet < m_sizes.size() ? m_sizes.at(sheet) : QSizeF();
}

int Backend::matchFor(int sheet) const {
    return sheet >= 0 && sheet < m_matches.size() ? m_matches.at(sheet) : -1;
}

void Backend::openDrawingSet() {
    if (!m_picker)
        return;
    m_picking = Target::Current;
    m_picker->openPdf(tr("Open Drawing Set"));
}

void Backend::openPrevious() {
    if (!m_picker)
        return;
    if (m_fileName.isEmpty()) {
        setError(tr("Open a drawing set before comparing it with an older revision."));
        return;
    }
    m_picking = Target::Previous;
    m_picker->openPdf(tr("Open Previous Revision"));
}

QString Backend::describe(int pdfError) const {
    switch (QPdfDocument::Error(pdfError)) {
    case QPdfDocument::Error::FileNotFound: return tr("The file could not be found.");
    case QPdfDocument::Error::InvalidFileFormat: return tr("The file is not a valid PDF.");
    case QPdfDocument::Error::IncorrectPassword: return tr("The PDF is password protected.");
    case QPdfDocument::Error::UnsupportedSecurityScheme: return tr("The PDF uses an unsupported security scheme.");
    case QPdfDocument::Error::DataNotYetAvailable: return tr("The PDF is not fully downloaded yet.");
    default: return tr("The PDF could not be read.");
    }
}

// Loads into a fresh document and swaps it in only once it opened, so a
// file that fails to load leaves whatever was open on screen.
bool Backend::loadInto(Target target, const QUrl &url, const QString &password) {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    const QString name = QFileInfo(path).fileName();
    auto *document = new QPdfDocument(this);
    if (!password.isEmpty())
        document->setPassword(password);
    const auto status = document->load(path);
    if (status != QPdfDocument::Error::None) {
        delete document;
        setError(tr("Could not open %1: %2").arg(name, describe(int(status))));
        return false;
    }
    if (document->pageCount() == 0) {
        delete document;
        setError(tr("%1 has no sheets.").arg(name));
        return false;
    }

    QStringList labels;
    QVector<QSizeF> sizes;
    for (int page = 0; page < document->pageCount(); ++page) {
        labels.append(document->pageLabel(page));
        sizes.append(document->pagePointSize(page));
    }

    QPdfDocument *replaced;
    {
        QMutexLocker locker(&m_lock);
        if (target == Target::Current) {
            replaced = std::exchange(m_current, document);
            m_fileName = name;
            m_filePath = QFileInfo(path).absoluteFilePath();
            m_currentPassword = password;
            m_labels = labels;
            m_sizes = sizes;
        } else {
            replaced = std::exchange(m_previous, document);
            m_previousFileName = name;
            m_previousFilePath = QFileInfo(path).absoluteFilePath();
            m_previousPassword = password;
            m_previousLabels = labels;
        }
    }
    delete replaced;
    setError({});
    return true;
}

bool Backend::load(const QUrl &url, const QString &password) {
    stopScan();
    if (!loadInto(Target::Current, url, password)) {
        startScan();
        return false;
    }
    m_contentHash.clear();
    rematch();
    ++m_generation;
    startScan();
    m_sheet = 0;
    emit documentsChanged();
    emit sheetChanged();
    return true;
}

bool Backend::loadPrevious(const QUrl &url, const QString &password) {
    if (m_fileName.isEmpty()) {
        setError(tr("Open a drawing set before comparing it with an older revision."));
        return false;
    }
    stopScan();
    if (!loadInto(Target::Previous, url, password)) {
        startScan();
        return false;
    }
    rematch();
    ++m_generation;
    startScan();
    emit documentsChanged();
    emit sheetChanged();
    setMode("overlay");
    return true;
}
void Backend::closePrevious() {
    stopScan();
    {
        QMutexLocker locker(&m_lock);
        m_previous->close();
        m_previousFileName.clear();
        m_previousFilePath.clear();
        m_previousPassword.clear();
        m_previousLabels.clear();
    }
    rematch();
    ++m_generation;
    startScan();
    setMode("current");
    emit documentsChanged();
    emit sheetChanged();
}

void Backend::rematch() {
    QMutexLocker locker(&m_lock);
    m_matches = m_previousFileName.isEmpty() ? QVector<int>(m_labels.size(), -1)
                                             : matchSheets(m_labels, m_previousLabels);
    m_alignments = QVector<std::optional<Compare::Alignment>>(m_labels.size());
    ++m_alignmentEpoch;
}

QVector<int> Backend::matchSheets(const QStringList &current, const QStringList &previous) {
    // Labels that are just the page number say nothing about the sheet, so
    // only real labels (A-101, S2.01) are matched by name. Case and surrounding
    // space don't count: revisions rarely agree on either.
    static const QRegularExpression pageNumber("^\\d+$");
    auto real = [&](const QString &label) {
        const QString trimmed = label.trimmed();
        return !trimmed.isEmpty() && !pageNumber.match(trimmed).hasMatch();
    };
    auto key = [](const QString &label) { return label.trimmed().toCaseFolded(); };

    QHash<QString, int> byLabel;
    for (int i = 0; i < previous.size(); ++i)
        if (real(previous.at(i)) && !byLabel.contains(key(previous.at(i))))
            byLabel.insert(key(previous.at(i)), i);

    QVector<int> matches(current.size(), -1);
    QVector<bool> claimed(previous.size(), false);
    for (int i = 0; i < current.size(); ++i) {
        if (real(current.at(i)) && byLabel.contains(key(current.at(i)))) {
            const int match = byLabel.value(key(current.at(i)));
            matches[i] = match;
            claimed[match] = true;
        }
    }
    // A page with no real label still lines up by position when that older
    // page isn't already paired, so an unlabeled print compares with a labeled set.
    for (int i = 0; i < current.size(); ++i) {
        if (matches[i] >= 0 || real(current.at(i)) || i >= previous.size() || claimed[i])
            continue;
        matches[i] = i;
        claimed[i] = true;
    }
    return matches;
}

QSize Backend::renderSize(const QSizeF &points, const QSize &requested) {
    if (points.isEmpty())
        return {};
    QSizeF size = points;
    if (requested.width() > 0 && requested.height() > 0)
        size = points.scaled(QSizeF(requested), Qt::KeepAspectRatio);
    else if (requested.width() > 0)
        size = QSizeF(requested.width(), points.height() * requested.width() / points.width());
    else if (requested.height() > 0)
        size = QSizeF(points.width() * requested.height() / points.height(), requested.height());
    else
        size = points.scaled(QSizeF(1600, 1600), Qt::KeepAspectRatio);
    const double longEdge = qMax(size.width(), size.height());
    if (longEdge > maxRenderEdge)
        size *= maxRenderEdge / longEdge;
    return QSize(qMax(1, qRound(size.width())), qMax(1, qRound(size.height())));
}

namespace {

// Renders the clip of a page drawn at full size. Qt PDF (6.11) scales a
// clipped render by (width - 1) / width, from QRect::right(); asking for a
// page that much bigger cancels it, so tiles line up with whole-page renders.
QImage renderClip(QPdfDocument *document, int page, const QSize &full, const QRect &clip) {
    if (clip == QRect(QPoint(), full) || clip.width() < 2 || clip.height() < 2)
        return document->render(page, full);
    QPdfDocumentRenderOptions options;
    options.setScaledSize(QSize(qRound(full.width() * clip.width() / (clip.width() - 1.0)),
                                qRound(full.height() * clip.height() / (clip.height() - 1.0))));
    options.setScaledClipRect(clip);
    return document->render(page, clip.size(), options);
}

}

QImage Backend::render(const QString &id, const QSize &requested) {
    // "<kind>/<generation>/<sheet>" is a whole sheet within requested;
    // "<kind>/<generation>/<sheet>/<W>x<H>/<x>,<y>,<w>,<h>" is a tile: that
    // clip of the sheet drawn W by H pixels.
    const QStringList parts = id.split('/');
    if (parts.size() != 3 && parts.size() != 5)
        return {};
    const QString kind = parts.at(0);
    const int sheet = parts.at(2).toInt();
    QSize full;
    QRect clip;
    if (parts.size() == 5) {
        const QStringList size = parts.at(3).split('x'), rect = parts.at(4).split(',');
        if (size.size() != 2 || rect.size() != 4)
            return {};
        full = QSize(size[0].toInt(), size[1].toInt());
        clip = QRect(rect[0].toInt(), rect[1].toInt(), rect[2].toInt(), rect[3].toInt());
        if (full.isEmpty() || full.width() > 200000 || full.height() > 200000 || clip.isEmpty()
            || clip.width() > 4096 || clip.height() > 4096)
            return {};
    }

    const Compare::Alignment alignment = kind == "current" ? Compare::Alignment() : alignmentFor(sheet);
    // Overlay tiles render a little past their edges, so ink just over the
    // border still counts when telling moved lines from changed ones.
    const int pad = kind == "overlay" && parts.size() == 5 ? Compare::defaultTolerance + 2 : 0;
    QImage older, newer;
    {
        QMutexLocker locker(&m_lock);
        if (sheet < 0 || sheet >= m_sizes.size())
            return {};
        if (full.isEmpty()) {
            full = renderSize(m_sizes.at(sheet), requested);
            clip = QRect(QPoint(), full);
        }
        const QRect padded = clip.adjusted(-pad, -pad, pad, pad);
        const int match = sheet < m_matches.size() ? m_matches.at(sheet) : -1;
        if (kind == "current" || kind == "overlay")
            newer = renderClip(m_current, sheet, full, padded);
        // The older revision draws at its aligned scale and offset, so both
        // revisions line up pixel for pixel whatever their page sizes.
        if ((kind == "previous" || kind == "overlay") && match >= 0 && match < m_previous->pageCount()) {
            const QSize olderFull(qRound(full.width() * alignment.scaleX), qRound(full.height() * alignment.scaleY));
            const QPoint offset(qRound(alignment.offsetX * full.width()), qRound(alignment.offsetY * full.height()));
            older = renderClip(m_previous, match, olderFull, padded.translated(-offset));
        }
    }
    if (kind == "current")
        return newer;
    if (kind == "previous")
        return older;
    if (kind == "overlay") {
        const QImage overlay = Compare::overlay(older, newer);
        return pad ? overlay.copy(pad, pad, clip.width(), clip.height()) : overlay;
    }
    return {};
}

void Backend::startScan() {
    m_analysis = QVector<Analysis>(sheetCount());
    m_analyzed = 0;
    ++m_analysisRevision;
    if (!hasPrevious()) {
        emit analysisChanged();
        return;
    }
    // New sheets have nothing to compare with, so they're done already.
    for (int sheet = 0; sheet < sheetCount(); ++sheet) {
        if (matchFor(sheet) < 0) {
            m_analysis[sheet].done = true;
            ++m_analyzed;
        }
    }
    emit analysisChanged();

    const int generation = m_generation;
    const QVector<int> matches = m_matches;
    const QVector<QSizeF> sizes = m_sizes;
    const QString currentPath = m_filePath;
    const QString previousPath = m_previousFilePath;
    const QString currentPassword = m_currentPassword;
    const QString previousPassword = m_previousPassword;
    const int epoch = m_alignmentEpoch;
    m_scanGeneration = generation;
    // Its own documents, so a sheet being compared doesn't hold the lock the
    // viewer needs to render tiles.
    m_scan = QtConcurrent::run([this, generation, matches, sizes, currentPath, previousPath, currentPassword,
                                previousPassword, epoch] {
        QPdfDocument currentDoc, previousDoc;
        if (!currentPassword.isEmpty())
            currentDoc.setPassword(currentPassword);
        if (!previousPassword.isEmpty())
            previousDoc.setPassword(previousPassword);
        if (currentDoc.load(currentPath) != QPdfDocument::Error::None
            || previousDoc.load(previousPath) != QPdfDocument::Error::None)
            return;
        for (int sheet = 0; sheet < matches.size() && m_scanGeneration == generation; ++sheet) {
            const int match = matches.at(sheet);
            if (match < 0 || sheet >= sizes.size() || match >= previousDoc.pageCount())
                continue;
            const QSize size = renderSize(sizes.at(sheet), QSize(analysisEdge, analysisEdge));
            const QImage newer = currentDoc.render(sheet, size);
            const QImage older = previousDoc.render(match, size);
            const Compare::Alignment alignment = Compare::align(older, newer);
            const Compare::Changes changes = Compare::changes(Compare::aligned(older, size, alignment), newer);
            if (m_scanGeneration != generation)
                return;
            QMetaObject::invokeMethod(this, [this, generation, epoch, sheet, alignment, changes] {
                if (generation != m_generation || sheet >= m_analysis.size())
                    return;
                if (epoch == m_alignmentEpoch && sheet < m_alignments.size() && !m_alignments.at(sheet))
                    m_alignments[sheet] = alignment;
                m_analysis[sheet] = {true, changes};
                ++m_analyzed;
                ++m_analysisRevision;
                emit analysisChanged();
            }, Qt::QueuedConnection);
        }
    });
}

void Backend::stopScan() {
    m_scanGeneration = -1;
    m_scan.waitForFinished();
}

void Backend::waitForScan() {
    m_scan.waitForFinished();
    // Deliver the results the scan queued for this thread.
    QCoreApplication::sendPostedEvents(this);
}

std::optional<Compare::Changes> Backend::analyze(int sheet) {
    QImage older, newer;
    QSize size;
    std::optional<Compare::Alignment> alignment;
    int epoch;
    {
        QMutexLocker locker(&m_lock);
        epoch = m_alignmentEpoch;
        const int match = matchFor(sheet);
        if (match < 0 || sheet >= m_sizes.size() || match >= m_previous->pageCount())
            return std::nullopt;
        size = renderSize(m_sizes.at(sheet), QSize(analysisEdge, analysisEdge));
        newer = m_current->render(sheet, size);
        older = m_previous->render(match, size);
        alignment = m_alignments.value(sheet);
    }
    if (!alignment) {
        alignment = Compare::align(older, newer);
        QMutexLocker locker(&m_lock);
        if (epoch == m_alignmentEpoch && sheet < m_alignments.size())
            m_alignments[sheet] = alignment;
    }
    return Compare::changes(Compare::aligned(older, size, *alignment), newer);
}

Compare::Alignment Backend::alignmentFor(int sheet) {
    QImage older, newer;
    int epoch;
    {
        QMutexLocker locker(&m_lock);
        const int match = matchFor(sheet);
        if (match < 0 || sheet >= m_sizes.size() || match >= m_previous->pageCount())
            return {};
        if (const auto known = m_alignments.value(sheet))
            return *known;
        epoch = m_alignmentEpoch;
        const QSize size = renderSize(m_sizes.at(sheet), QSize(analysisEdge, analysisEdge));
        newer = m_current->render(sheet, size);
        older = m_previous->render(match, size);
    }
    const Compare::Alignment alignment = Compare::align(older, newer);
    QMutexLocker locker(&m_lock);
    if (epoch == m_alignmentEpoch && sheet < m_alignments.size())
        m_alignments[sheet] = alignment;
    return alignment;
}

bool Backend::isAligned(int sheet) const {
    QMutexLocker locker(&m_lock);
    const auto alignment = m_alignments.value(sheet);
    return alignment && !alignment->isIdentity();
}

QString Backend::sheetStatus(int sheet) const {
    if (!hasPrevious() || sheet < 0 || sheet >= m_analysis.size())
        return {};
    if (matchFor(sheet) < 0)
        return "new";
    const Analysis &analysis = m_analysis.at(sheet);
    return !analysis.done ? "pending" : analysis.changes.any() ? "changed" : "unchanged";
}

QVariantList Backend::changeRegions(int sheet) const {
    QVariantList regions;
    if (sheet >= 0 && sheet < m_analysis.size())
        for (const QRectF &region : m_analysis.at(sheet).changes.regions)
            regions.append(region);
    return regions;
}

int Backend::nextChangedSheet(int from, int step) const {
    const int count = sheetCount();
    step = step < 0 ? -1 : 1;
    for (int i = 1; i <= count; ++i) {
        const int sheet = ((from + step * i) % count + count) % count;
        const QString status = sheetStatus(sheet);
        if (status == "changed" || status == "new")
            return sheet;
    }
    return -1;
}

int Backend::changedCount() const {
    int count = 0;
    for (const Analysis &analysis : m_analysis)
        count += analysis.done && analysis.changes.any();
    return count;
}

int Backend::newCount() const {
    return hasPrevious() ? int(std::count(m_matches.begin(), m_matches.end(), -1)) : 0;
}

int Backend::removedCount() const {
    return int(removedSheets().size());
}

QStringList Backend::removedSheets() const {
    QStringList removed;
    if (!hasPrevious())
        return removed;
    for (int sheet = 0; sheet < m_previousLabels.size(); ++sheet)
        if (!m_matches.contains(sheet))
            removed.append(m_previousLabels.at(sheet).isEmpty() ? QString::number(sheet + 1) : m_previousLabels.at(sheet));
    return removed;
}

void Backend::setError(const QString &error) {
    if (error == m_error)
        return;
    m_error = error;
    emit errorChanged();
}

void Backend::setOpening(bool opening) {
    if (opening == m_opening)
        return;
    m_opening = opening;
    emit openingChanged();
}

void Backend::setPasswordPrompt(bool prompt, const QString &fileName) {
    const bool changed = prompt != m_passwordPrompt || fileName != m_passwordFile;
    m_passwordPrompt = prompt;
    m_passwordFile = prompt ? fileName : QString();
    if (!prompt)
        m_passwordUrl.clear();
    if (changed)
        emit passwordPromptChanged();
}

void Backend::openFile(const QUrl &url) {
    beginOpen(Target::Current, url);
}

void Backend::openPreviousFile(const QUrl &url) {
    beginOpen(Target::Previous, url);
}

void Backend::submitPassword(const QString &password) {
    if (!m_passwordPrompt || password.isEmpty())
        return;
    const QUrl url = m_passwordUrl;
    const Target target = m_passwordTarget;
    setPasswordPrompt(false);
    beginOpen(target, url, password);
}

void Backend::dismissPassword() {
    m_queuedPrevious.clear();
    m_queuedPreviousPassword.clear();
    setPasswordPrompt(false);
    if (!m_opening)
        startScan();
}

void Backend::beginOpen(Target target, const QUrl &url, const QString &password) {
    if (target == Target::Current) {
        m_queuedPrevious.clear();
        m_queuedPreviousPassword.clear();
    } else if (m_fileName.isEmpty()) {
        // A compare asked before the set has finished opening waits for it.
        if (m_opening) {
            m_queuedPrevious = url;
            m_queuedPreviousPassword = password;
            return;
        }
        setError(tr("Open a drawing set before comparing it with an older revision."));
        return;
    }
    stopScan();
    setError({});
    if (m_open.isRunning())
        m_retiredOpens.append(m_open);
    const int generation = ++m_openGeneration;
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    setPasswordPrompt(false);
    setOpening(true);
    const auto gui = thread();
    m_open = QtConcurrent::run([this, generation, target, path, password, gui] {
        const QString name = QFileInfo(path).fileName();
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            QMetaObject::invokeMethod(this, [this, generation, target, name] {
                applyOpen(target, generation, {}, {}, name, {}, {}, {}, nullptr, int(QPdfDocument::Error::FileNotFound),
                          false);
            }, Qt::QueuedConnection);
            return;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!hash.addData(&file)) {
            QMetaObject::invokeMethod(this, [this, generation, target, name] {
                applyOpen(target, generation, {}, {}, name, {}, {}, {}, nullptr, int(QPdfDocument::Error::Unknown), false);
            }, Qt::QueuedConnection);
            return;
        }
        const QByteArray digest = hash.result();
        file.close();

        auto *document = new QPdfDocument;
        if (!password.isEmpty())
            document->setPassword(password);
        const auto status = document->load(path);
        if (status == QPdfDocument::Error::IncorrectPassword) {
            delete document;
            QMetaObject::invokeMethod(this, [this, generation, target, path, name] {
                applyOpen(target, generation, path, {}, name, {}, {}, {}, nullptr, int(QPdfDocument::Error::IncorrectPassword),
                          true);
            }, Qt::QueuedConnection);
            return;
        }
        if (status != QPdfDocument::Error::None || document->pageCount() == 0) {
            const int error = status != QPdfDocument::Error::None ? int(status) : -1;
            delete document;
            QMetaObject::invokeMethod(this, [this, generation, target, name, error] {
                applyOpen(target, generation, {}, {}, name, {}, {}, {}, nullptr, error, false);
            }, Qt::QueuedConnection);
            return;
        }
        QStringList labels;
        QVector<QSizeF> sizes;
        for (int page = 0; page < document->pageCount(); ++page) {
            labels.append(document->pageLabel(page));
            sizes.append(document->pagePointSize(page));
        }
        document->moveToThread(gui);
        QMetaObject::invokeMethod(this, [this, generation, target, path, password, name, labels, sizes, digest, document] {
            applyOpen(target, generation, path, password, name, labels, sizes, digest, document, int(QPdfDocument::Error::None),
                      false);
        }, Qt::QueuedConnection);
    });
}

void Backend::applyOpen(Target target, int generation, const QString &path, const QString &password, const QString &name,
                        const QStringList &labels, const QVector<QSizeF> &sizes, const QByteArray &hash,
                        QPdfDocument *document, int pdfError, bool needsPassword) {
    if (generation != m_openGeneration) {
        delete document;
        return;
    }
    if (needsPassword) {
        m_passwordTarget = target;
        m_passwordUrl = QUrl::fromLocalFile(path);
        setOpening(false);
        setPasswordPrompt(true, name);
        return;
    }
    if (!document) {
        m_queuedPrevious.clear();
        m_queuedPreviousPassword.clear();
        setOpening(false);
        setError(pdfError < 0 ? tr("%1 has no sheets.").arg(name)
                              : tr("Could not open %1: %2").arg(name, describe(pdfError)));
        startScan();
        return;
    }

    document->setParent(this);
    QPdfDocument *replaced = nullptr;
    {
        QMutexLocker locker(&m_lock);
        if (target == Target::Current) {
            replaced = std::exchange(m_current, document);
            m_fileName = name;
            m_filePath = QFileInfo(path).absoluteFilePath();
            m_currentPassword = password;
            m_contentHash = hash;
            m_labels = labels;
            m_sizes = sizes;
        } else {
            replaced = std::exchange(m_previous, document);
            m_previousFileName = name;
            m_previousFilePath = QFileInfo(path).absoluteFilePath();
            m_previousPassword = password;
            m_previousLabels = labels;
        }
    }
    delete replaced;
    setError({});
    setOpening(false);
    rematch();
    ++m_generation;
    if (target == Target::Current)
        m_sheet = 0;
    startScan();
    emit documentsChanged();
    emit sheetChanged();
    if (target == Target::Previous)
        setMode("overlay");

    if (target == Target::Current && !m_queuedPrevious.isEmpty()) {
        const QUrl next = m_queuedPrevious;
        const QString nextPassword = m_queuedPreviousPassword;
        m_queuedPrevious.clear();
        m_queuedPreviousPassword.clear();
        beginOpen(Target::Previous, next, nextPassword);
    }
}
