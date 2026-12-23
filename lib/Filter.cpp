/*
    Copyright 2007-2008 by Robert Knight <robertknight@gmail.com>

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
    02110-1301  USA.
*/

// Own
#include "Filter.h"

// System
#include <iostream>
#include <cstdlib>
#include <utility>
#include <sys/stat.h>
#include <sys/xattr.h>

// Qt
#include <QAction>
#include <QApplication>
#include <QtAlgorithms>
#include <QClipboard>
#include <QString>
#include <QTextStream>
#include <QSharedData>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QDir>
#include <QProcess>
#include <QStandardPaths>
#include <QDesktopServices>
#include <QUrl>

// KDE
//#include <KLocale>
//#include <KRun>

// Konsole
#include "TerminalCharacterDecoder.h"
#include "konsole_wcwidth.h"

using namespace Konsole;

FilterChain::~FilterChain()
{
    QMutableListIterator<Filter*> iter(*this);

    while ( iter.hasNext() )
    {
        Filter* filter = iter.next();
        iter.remove();
        delete filter;
    }
}

RegExpFilter* FilterChain::getRegExpFilter(const QString& name) const
{
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
    {
        Filter* filter = iter.next();
        if (auto f = qobject_cast<RegExpFilter*>(filter))
        {
            if (qobject_cast<UrlFilter*>(filter) == nullptr)
            {
                if (name.isEmpty() || f->objectName() == name)
                {
                    return f;
                }
            }
        }
    }
    return nullptr;
}

void FilterChain::addFilter(Filter* filter)
{
    append(filter);
}
void FilterChain::removeFilter(Filter* filter)
{
    removeAll(filter);
}
bool FilterChain::containsFilter(Filter* filter)
{
    return contains(filter);
}
void FilterChain::reset()
{
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
        iter.next()->reset();
}
void FilterChain::setBuffer(const QString* buffer , const QList<int>* linePositions)
{
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
        iter.next()->setBuffer(buffer,linePositions);
}
void FilterChain::process()
{
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
        iter.next()->process();
}
void FilterChain::clear()
{
    QList<Filter*>::clear();
}
Filter::HotSpot* FilterChain::hotSpotAt(int line , int column) const
{
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
    {
        Filter* filter = iter.next();
        Filter::HotSpot* spot = filter->hotSpotAt(line,column);
        if ( spot != nullptr )
        {
            return spot;
        }
    }

    return nullptr;
}

QList<Filter::HotSpot*> FilterChain::hotSpots() const
{
    QList<Filter::HotSpot*> list;
    QListIterator<Filter*> iter(*this);
    while (iter.hasNext())
    {
        Filter* filter = iter.next();
        list << filter->hotSpots();
    }
    return list;
}
//QList<Filter::HotSpot*> FilterChain::hotSpotsAtLine(int line) const;

TerminalImageFilterChain::TerminalImageFilterChain()
: _buffer(nullptr)
, _linePositions(nullptr)
{
}

TerminalImageFilterChain::~TerminalImageFilterChain()
{
    delete _buffer;
    delete _linePositions;
}

void TerminalImageFilterChain::setImage(const Character* const image , int lines , int columns, const QVector<LineProperty>& lineProperties)
{
    if (empty())
        return;

    // reset all filters and hotspots
    reset();

    PlainTextDecoder decoder;
    // Include trailing whitespace because otherwise, if a string is wrapped at
    // the end of a space, that space will not be taken into account in _buffer.
    decoder.setTrailingWhitespace(true);

    // setup new shared buffers for the filters to process on
    QString* newBuffer = new QString();
    QList<int>* newLinePositions = new QList<int>();
    setBuffer( newBuffer , newLinePositions );

    // free the old buffers
    delete _buffer;
    delete _linePositions;

    _buffer = newBuffer;
    _linePositions = newLinePositions;

    QTextStream lineStream(_buffer);
    decoder.begin(&lineStream);

    for (int i=0 ; i < lines ; i++)
    {
        _linePositions->append(_buffer->length());
        decoder.decodeLine(image + i*columns,columns,LINE_DEFAULT);

        bool wrapped = lineProperties.value(i,LINE_DEFAULT) & LINE_WRAPPED;

        // pretend that each line ends with a newline character.
        // this prevents a link that occurs at the end of one line
        // being treated as part of a link that occurs at the start of the next line
        //
        // the downside is that links which are spread over more than one line are not
        // highlighted.
        //
        // TODO - Use the "line wrapped" attribute associated with lines in a
        // terminal image to avoid adding this imaginary character for wrapped
        // lines
        if ( !wrapped )
            lineStream << QLatin1Char('\n');
    }
    decoder.end();
}

Filter::Filter() :
_linePositions(nullptr),
_buffer(nullptr)
{
}

Filter::~Filter()
{
    qDeleteAll(_hotspotList);
    _hotspotList.clear();
}
void Filter::reset()
{
    qDeleteAll(_hotspotList);
    _hotspots.clear();
    _hotspotList.clear();
}

void Filter::setBuffer(const QString* buffer , const QList<int>* linePositions)
{
    _buffer = buffer;
    _linePositions = linePositions;
}

void Filter::getLineColumn(int position , int& startLine , int& startColumn)
{
    Q_ASSERT( _linePositions );
    Q_ASSERT( _buffer );


    for (int i = 0 ; i < _linePositions->count() ; i++)
    {
        int nextLine = 0;

        if ( i == _linePositions->count()-1 )
            nextLine = _buffer->length() + 1;
        else
            nextLine = _linePositions->value(i+1);

        if ( _linePositions->value(i) <= position && position < nextLine )
        {
            startLine = i;
            startColumn = string_width(buffer()->mid(_linePositions->value(i),position - _linePositions->value(i)).toStdWString());
            return;
        }
    }
}


/*void Filter::addLine(const QString& text)
{
    _linePositions << _buffer.length();
    _buffer.append(text);
}*/

const QString* Filter::buffer()
{
    return _buffer;
}
Filter::HotSpot::~HotSpot()
{
}
void Filter::addHotSpot(HotSpot* spot)
{
    _hotspotList << spot;

    for (int line = spot->startLine() ; line <= spot->endLine() ; line++)
    {
        _hotspots.insert(line,spot);
    }
}
QList<Filter::HotSpot*> Filter::hotSpots() const
{
    return _hotspotList;
}
QList<Filter::HotSpot*> Filter::hotSpotsAtLine(int line) const
{
    return _hotspots.values(line);
}

Filter::HotSpot* Filter::hotSpotAt(int line , int column) const
{
    QListIterator<HotSpot*> spotIter(_hotspots.values(line));

    while (spotIter.hasNext())
    {
        HotSpot* spot = spotIter.next();

        if ( spot->startLine() == line && spot->startColumn() > column )
            continue;
        if ( spot->endLine() == line && spot->endColumn() < column )
            continue;

        return spot;
    }

    return nullptr;
}

Filter::HotSpot::HotSpot(int startLine , int startColumn , int endLine , int endColumn)
    : _startLine(startLine)
    , _startColumn(startColumn)
    , _endLine(endLine)
    , _endColumn(endColumn)
    , _type(NotSpecified)
{
}
QList<QAction*> Filter::HotSpot::actions()
{
    return QList<QAction*>();
}
int Filter::HotSpot::startLine() const
{
    return _startLine;
}
int Filter::HotSpot::endLine() const
{
    return _endLine;
}
int Filter::HotSpot::startColumn() const
{
    return _startColumn;
}
int Filter::HotSpot::endColumn() const
{
    return _endColumn;
}
Filter::HotSpot::Type Filter::HotSpot::type() const
{
    return _type;
}
void Filter::HotSpot::setType(Type type)
{
    _type = type;
}

RegExpFilter::RegExpFilter()
{
}

RegExpFilter::HotSpot::HotSpot(int startLine,int startColumn,int endLine,int endColumn)
    : Filter::HotSpot(startLine,startColumn,endLine,endColumn)
{
    setType(Marker);
}

void RegExpFilter::HotSpot::activate(const QString&)
{
}

void RegExpFilter::HotSpot::setCapturedTexts(const QStringList& texts)
{
    _capturedTexts = texts;
}
QStringList RegExpFilter::HotSpot::capturedTexts() const
{
    return _capturedTexts;
}

void RegExpFilter::setRegExp(const QRegularExpression& regExp)
{
    _searchText = regExp;
}
QRegularExpression RegExpFilter::regExp() const
{
    return _searchText;
}
/*void RegExpFilter::reset(int)
{
    _buffer = QString();
}*/
void RegExpFilter::process()
{
    const QString* text = buffer();

    Q_ASSERT( text );

    // ignore any regular expressions which match an empty string.
    // otherwise the while loop below will run indefinitely
    static const QString emptyString;
    auto match = _searchText.match(emptyString, 0,
        QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
    if (match.hasMatch())
        return;

    match = _searchText.match(*text);
    while (match.hasMatch()) {
        int startLine = 0;
        int endLine = 0;
        int startColumn = 0;
        int endColumn = 0;

        QStringList captureList;
        for (int i = 0; i <= match.lastCapturedIndex(); i++) {
            QString text = match.captured(i);
            captureList.append(text);
        }

        getLineColumn(match.capturedStart(), startLine, startColumn);
        getLineColumn(match.capturedEnd(), endLine, endColumn);

        RegExpFilter::HotSpot* spot = newHotSpot(startLine, startColumn, endLine, endColumn);
        spot->setCapturedTexts(captureList);

        addHotSpot(spot);

        // if capturedLength == 0, the program will get stuck in an infinite loop
        if (match.capturedLength() == 0) {
            break;
        }

        match = _searchText.match(*text, match.capturedEnd());
    }
}

RegExpFilter::HotSpot* RegExpFilter::newHotSpot(int startLine,int startColumn,
                                                int endLine,int endColumn)
{
    return new RegExpFilter::HotSpot(startLine,startColumn,
                                                  endLine,endColumn);
}
RegExpFilter::HotSpot* UrlFilter::newHotSpot(int startLine,int startColumn,int endLine,
                                                    int endColumn)
{
    HotSpot *spot = new UrlFilter::HotSpot(startLine,startColumn,
                                               endLine,endColumn);
    connect(spot->getUrlObject(), &FilterObject::activated, this, &UrlFilter::activated);
    return spot;
}

UrlFilter::HotSpot::HotSpot(int startLine,int startColumn,int endLine,int endColumn)
: RegExpFilter::HotSpot(startLine,startColumn,endLine,endColumn)
, _urlObject(new FilterObject(this))
{
    setType(Link);
}

UrlFilter::HotSpot::UrlType UrlFilter::HotSpot::urlType() const
{
    QString url = UrlFilter::trimUrlBoundary(capturedTexts().constFirst());

    if ( FullUrlRegExp.match(url).hasMatch() )
        return StandardUrl;
    else if ( EmailAddressRegExp.match(url).hasMatch() )
        return Email;
    else
        return Unknown;
}

void UrlFilter::HotSpot::activate(const QString& actionName)
{
    const QString url = UrlFilter::trimUrlBoundary(capturedTexts().constFirst());

    if ( actionName == QLatin1String("copy-action") )
    {
        QApplication::clipboard()->setText(url);
        return;
    }

    if ( actionName.isEmpty() || actionName == QLatin1String("open-action") || actionName == QLatin1String("click-action") )
        _urlObject->emitActivated(UrlFilter::urlToOpen(url), actionName != QLatin1String("click-action"));
}

QUrl UrlFilter::urlToOpen(const QString& url)
{
    QString text = url;
    if ( FullUrlRegExp.match(text).hasMatch() )
    {
        // if the URL path does not include the protocol ( eg. "www.kde.org" ) then
        // prepend http:// ( eg. "www.kde.org" --> "http://www.kde.org" )
        if (!text.contains(QLatin1String("://")))
            text.prepend(QLatin1String("http://"));
    }
    else if ( EmailAddressRegExp.match(text).hasMatch() )
    {
        text.prepend(QLatin1String("mailto:"));
    }
    return QUrl(text, QUrl::StrictMode);
}

QString UrlFilter::urlAt(const QString& line, int column, int* start, int* end)
{
    // As RegExpFilter::process() goes through a line: each match from where
    // the last one ended.
    QRegularExpressionMatch match = CompleteUrlRegExp.match(line);
    while (match.hasMatch() && match.capturedLength() > 0 && match.capturedStart() <= column) {
        if (column < match.capturedEnd()) {
            const QString url = trimUrlBoundary(match.captured());
            if (url.isEmpty())
                return QString();
            if (start)
                *start = match.capturedStart();
            if (end)
                *end = match.capturedStart() + url.length();
            return url;
        }
        match = CompleteUrlRegExp.match(line, match.capturedEnd());
    }
    return QString();
}

// Note:  Altering these regular expressions can have a major effect on the performance of the filters
// used for finding URLs in the text, especially if they are very general and could match very long
// pieces of text.
// Please be careful when altering them.

//regexp matches:
// full url:
// protocolname:// or www. followed by anything other than whitespaces, <, >, ' or ", and ends before whitespaces, <, >, ', ", ], !, comma and dot
const QRegularExpression UrlFilter::FullUrlRegExp(QLatin1String("(www\\.(?!\\.)|[a-z][a-z0-9+.-]*://)[^\\s<>'\"]+[^!,\\.\\s<>'\"\\]]"));
// email address:
// [word chars, dots or dashes]@[word chars, dots or dashes].[word chars]
const QRegularExpression UrlFilter::EmailAddressRegExp(QLatin1String("\\b(\\w|\\.|-)+@(\\w|\\.|-)+\\.\\w+\\b"));

// matches full url or email address
const QRegularExpression UrlFilter::CompleteUrlRegExp(QLatin1Char('(')+FullUrlRegExp.pattern()+QLatin1Char('|')+
                                            EmailAddressRegExp.pattern()+QLatin1Char(')'));

UrlFilter::UrlFilter()
{
    setRegExp( CompleteUrlRegExp );
}

QString UrlFilter::trimUrlBoundary(const QString& url)
{
    QString result = url;

    auto openingFor = [](QChar close) -> QChar {
        if (close == QLatin1Char(')')) return QLatin1Char('(');
        if (close == QLatin1Char(']')) return QLatin1Char('[');
        if (close == QLatin1Char('}')) return QLatin1Char('{');
        return QChar();
    };

    while (!result.isEmpty()) {
        const QChar last = result.back();

        // Trailing characters that terminate a URL in prose but are almost never
        // part of the address: sentence punctuation and quotes (straight and
        // typographic). This is the single boundary point feeding BOTH the
        // context-menu Copy (TerminalDisplay::hotSpotTextAt) and Open
        // (activateHotSpot -> HotSpot::activate), plus the raw-line reconstruction,
        // so cleaning here fixes all of them at once. The regex already excludes a
        // trailing '"'/'\'' from a single-line capture; this also covers the
        // link read from its rows (brokenLinkAt), where the text holds an adjacent
        // quote (e.g. echo "https://example.com"). Closing brackets are handled by
        // the balance check below (dropped only when they have no matching opener).
        if (last == QLatin1Char('!') ||
            last == QLatin1Char(',') ||
            last == QLatin1Char('.') ||
            last == QLatin1Char(';') ||
            last == QLatin1Char(':') ||
            last == QLatin1Char('?') ||
            last == QLatin1Char('"') ||
            last == QLatin1Char('\'') ||
            last == QChar(0x201D) /* right double quotation mark */ ||
            last == QChar(0x2019) /* right single quotation mark */) {
            result.chop(1);
            continue;
        }

        const QChar open = openingFor(last);
        if (open.isNull())
            break;

        int balance = 0;
        for (QChar c : std::as_const(result)) {
            if (c == open)
                ++balance;
            else if (c == last)
                --balance;
        }

        if (balance < 0) {
            result.chop(1);
            continue;
        }

        break;
    }

    return result;
}

UrlFilter::HotSpot::~HotSpot()
{
    delete _urlObject;
}

void FilterObject::emitActivated(const QUrl& url, bool fromContextMenu)
{
    emit activated(url, fromContextMenu);
}

void FilterObject::activate()
{
    _filter->activate(sender()->objectName());
}

FilterObject* UrlFilter::HotSpot::getUrlObject() const
{
    return _urlObject;
}

QList<QAction*> UrlFilter::HotSpot::actions()
{
    QList<QAction*> list;

    const UrlType kind = urlType();

    QAction* openAction = new QAction(_urlObject);
    QAction* copyAction = new QAction(_urlObject);;

    Q_ASSERT( kind == StandardUrl || kind == Email );

    if ( kind == StandardUrl )
    {
        openAction->setText(QObject::tr("Open Link"));
        copyAction->setText(QObject::tr("Copy Link Address"));
    }
    else if ( kind == Email )
    {
        openAction->setText(QObject::tr("Send Email To..."));
        copyAction->setText(QObject::tr("Copy Email Address"));
    }

    // object names are set here so that the hotspot performs the
    // correct action when activated() is called with the triggered
    // action passed as a parameter.
    openAction->setObjectName( QLatin1String("open-action" ));
    copyAction->setObjectName( QLatin1String("copy-action" ));

    QObject::connect( openAction , &QAction::triggered , _urlObject , &FilterObject::activate );
    QObject::connect( copyAction , &QAction::triggered , _urlObject , &FilterObject::activate );

    list << openAction;
    list << copyAction;

    return list;
}

// FilePathFilter implementation

const QRegularExpression FilePathFilter::FilePathRegExp(
    QLatin1String(
        "(\"[^\"\\n]+\\.\\w{1,10}\"|"
        "'[^'\\n]+\\.\\w{1,10}'|"
        "(?:\\./|\\.\\./|/)(?:(?:[\\w.@+\\-\\\\ ]+)/)*[\\w.@+\\-\\\\ ]+\\.\\w{1,10}(?=[\\s:;,\"')>`]|$)|"
        "/(?:[\\w.@+\\-]+/)+[\\w.@+\\-]*(?=[\\s:;,\"')>`]|$)|"
        // ~ and ~/... as a word of its own: a file with an extension (spaces
        // allowed, as for /...), else ~ and any folders below it
        "(?:^|(?<=[\\s\"'`(]))~/(?:(?:[\\w.@+\\-\\\\ ]+)/)*[\\w.@+\\-\\\\ ]+\\.\\w{1,10}(?=[\\s:;,\"')>`]|$)|"
        "(?:^|(?<=[\\s\"'`(]))~(?:/[\\w.@+\\-]+)*/?(?=[\\s:;,\"')>`]|$)|"
        "(?:(?:[\\w.@+-]+)/)+[\\w.@+-]+\\.\\w{1,10}|"
        "(?:^|(?<=\\s))[\\w@+-][\\w.@+-]*\\.\\w{1,10})"
        "(?::(\\d+)(?::(\\d+))?)?"
    ),
    QRegularExpression::MultilineOption
);

FilePathFilter::FilePathFilter()
{
    setRegExp(FilePathRegExp);
}

void FilePathFilter::setWorkingDirectory(const QString& dir)
{
    _workingDir = dir;
}

void FilePathFilter::setEditorCommand(const QString& cmd)
{
    _editorCommand = cmd;
}

RegExpFilter::HotSpot* FilePathFilter::newHotSpot(int startLine, int startColumn, int endLine, int endColumn)
{
    auto *spot = new FilePathFilter::HotSpot(startLine, startColumn, endLine, endColumn);
    spot->setWorkingDirectory(_workingDir);
    spot->setEditorCommand(_editorCommand);
    return spot;
}

FilePathFilter::HotSpot::HotSpot(int startLine, int startColumn, int endLine, int endColumn)
    : RegExpFilter::HotSpot(startLine, startColumn, endLine, endColumn)
{
    setType(FilePath);
}

QString FilePathFilter::HotSpot::filePath() const
{
    QStringList texts = capturedTexts();
    QString path = texts.size() > 1 ? texts.at(1) : (texts.size() > 0 ? texts.at(0) : QString());
    // Strip surrounding quotes
    if (path.length() >= 2 &&
        ((path.startsWith(QLatin1Char('"')) && path.endsWith(QLatin1Char('"'))) ||
         (path.startsWith(QLatin1Char('\'')) && path.endsWith(QLatin1Char('\''))))) {
        path = path.mid(1, path.length() - 2);
    }
    // Unescape backslash-space
    path.replace(QLatin1String("\\ "), QLatin1String(" "));
    return path;
}

int FilePathFilter::HotSpot::lineNumber() const
{
    QStringList texts = capturedTexts();
    if (texts.size() > 2 && !texts.at(2).isEmpty())
        return texts.at(2).toInt();
    return 1;
}

int FilePathFilter::HotSpot::columnNumber() const
{
    QStringList texts = capturedTexts();
    if (texts.size() > 3 && !texts.at(3).isEmpty())
        return texts.at(3).toInt();
    return 1;
}

void FilePathFilter::HotSpot::setWorkingDirectory(const QString& dir)
{
    _workingDir = dir;
}

void FilePathFilter::HotSpot::setEditorCommand(const QString& cmd)
{
    _editorCommand = cmd;
}

// What macOS's `open` is given to show the file @p path without running it. The
// app of its type would run a script, an installer or a .jar, and go wherever a
// .webloc leads, so a file opens with it only when that app just shows it. Text
// opens in the text editor, and anything else is shown in Finder.
static QStringList openArguments(const QString& path)
{
    // Pictures, sounds, films, PDFs, and the documents that hold no macros
    static const QStringList shownByTheirApp = QStringLiteral(
        "png jpg jpeg gif tif tiff bmp webp heic heif avif ico icns jp2 psd "
        "mp3 m4a aac wav aif aiff flac caf ogg opus mp4 m4v mov mkv webm avi mpg mpeg "
        "pdf rtf docx xlsx pptx pages numbers key").split(QLatin1Char(' '));

    // What a symbolic link leads to is what opens
    const QFileInfo file(QFileInfo(path).canonicalFilePath());
    const QString target = file.filePath();
    const QByteArray name = QFile::encodeName(target);

    // A Finder alias opens what it leads to, whatever its own name. A pipe or a
    // file still in iCloud is not read: the GUI thread would wait for a writer,
    // or for the download.
    struct stat st;
    if (!file.isFile() || file.isAlias() || ::stat(name.constData(), &st) != 0 || (st.st_flags & SF_DATALESS))
        return { QStringLiteral("-R"), target };

    // The name picks the app, and some apps go by the content: it has to be of
    // the kind the name says, a document's at least the archive it is made of.
    const QMimeDatabase types;
    const QMimeType named = types.mimeTypeForFile(file, QMimeDatabase::MatchExtension);
    const QMimeType content = types.mimeTypeForFile(file, QMimeDatabase::MatchContent);
    const QString kind = content.name().section(QLatin1Char('/'), 0, 0, QString::SectionIncludeTrailingSep);
    const bool asNamed = !content.isDefault()
        && (named.inherits(content.name()) || (kind != QLatin1String("application/") && named.name().startsWith(kind)));

    // The attribute is Get Info's app for this one file, which can come with it
    if (asNamed && shownByTheirApp.contains(file.suffix().toLower()) && !file.isExecutable()
        && getxattr(name.constData(), "com.apple.LaunchServices.OpenWith", nullptr, 0, 0, 0) < 0)
        return { target };
    if (content.inherits(QStringLiteral("text/plain")) || file.size() == 0)
        return { QStringLiteral("-t"), target };
    return { QStringLiteral("-R"), target };
}

bool FilePathFilter::openInEditor(const QString& path, int line, int col, const QString& editorCmd)
{
    // Absolute, as a name that starts with "+" or "-" would be taken for an
    // option, and vim runs a command given as one.
    const QString resolvedPath = QDir::current().absoluteFilePath(path);
    if (path.isEmpty() || !QFile::exists(resolvedPath))
        return false;

    // Determine editor
    QString editor = editorCmd;
    if (editor.isEmpty()) {
        // Try $VISUAL / $EDITOR first (user's explicit choice)
        QByteArray visual = qgetenv("VISUAL");
        if (!visual.isEmpty()) {
            editor = QString::fromUtf8(visual);
        } else {
            QByteArray editorEnv = qgetenv("EDITOR");
            if (!editorEnv.isEmpty()) {
                editor = QString::fromUtf8(editorEnv);
            }
        }
        // If env var points to a terminal editor, ignore it for detached launch
        if (!editor.isEmpty()) {
            QString base = QFileInfo(editor).baseName();
            if (base == QLatin1String("vim") || base == QLatin1String("nvim")
                || base == QLatin1String("nano") || base == QLatin1String("emacs")
                || base == QLatin1String("vi")) {
                editor.clear();
            }
        }
        // Auto-detect GUI editors
        if (editor.isEmpty()) {
            struct EditorCandidate { const char *name; QStringList extraPaths; };
            const EditorCandidate candidates[] = {
                { "cursor", { QLatin1String("/usr/local/bin/cursor"), QLatin1String("/opt/homebrew/bin/cursor") } },
                { "code",   { QLatin1String("/usr/local/bin/code"),   QLatin1String("/opt/homebrew/bin/code") } },
                { "subl",   { QLatin1String("/usr/local/bin/subl"),   QLatin1String("/opt/homebrew/bin/subl") } },
                { "gvim",   { QLatin1String("/usr/local/bin/gvim"),   QLatin1String("/opt/homebrew/bin/gvim") } },
                { "mvim",   { QLatin1String("/usr/local/bin/mvim"),   QLatin1String("/opt/homebrew/bin/mvim") } },
            };
            for (const auto& c : candidates) {
                QString found = QStandardPaths::findExecutable(QLatin1String(c.name));
                if (!found.isEmpty()) { editor = found; break; }
                for (const QString& path : c.extraPaths) {
                    if (QFile::exists(path)) { editor = path; break; }
                }
                if (!editor.isEmpty()) break;
            }
        }
    }

    // Build arguments based on editor
    if (!editor.isEmpty()) {
        QStringList args;
        QString editorBase = QFileInfo(editor).baseName();

        if (editorBase == QLatin1String("code") || editorBase == QLatin1String("cursor")) {
            args << QLatin1String("--goto")
                 << QString(QLatin1String("%1:%2:%3")).arg(resolvedPath).arg(line).arg(col);
        } else if (editorBase == QLatin1String("subl") || editorBase == QLatin1String("sublime_text")) {
            args << QString(QLatin1String("%1:%2:%3")).arg(resolvedPath).arg(line).arg(col);
        } else if (editorBase == QLatin1String("gvim") || editorBase == QLatin1String("mvim")) {
            args << QString(QLatin1String("+%1")).arg(line) << resolvedPath;
        } else if (editorBase == QLatin1String("emacsclient")) {
            args << QString(QLatin1String("+%1:%2")).arg(line).arg(col) << resolvedPath;
        } else {
            args << resolvedPath;
        }
        return QProcess::startDetached(editor, args);
    }

    // Fallback: macOS `open`
    return openPath(resolvedPath);
}

bool FilePathFilter::openPath(const QString& path)
{
    if (!QFile::exists(path))
        return false;
    if (QFileInfo(path).isDir())
        return openFolder(path);
    return QProcess::startDetached(QLatin1String("open"), openArguments(path));
}

bool FilePathFilter::openFolder(const QString& path)
{
    const QFileInfo folder(QFileInfo(path).canonicalFilePath());
    if (!folder.exists())
        return false;
    if (folder.isDir() && !folder.isBundle())
        return QDesktopServices::openUrl(QUrl::fromLocalFile(folder.filePath()));
    return QProcess::startDetached(QLatin1String("open"), { QStringLiteral("-R"), folder.filePath() });
}

QString FilePathFilter::expandHome(const QString& path)
{
    if (path == QLatin1String("~") || path.startsWith(QLatin1String("~/")))
        return QDir::homePath() + path.mid(1);
    return path;
}

namespace {

// How far the searches reach from the pointer. The line end search keeps its
// 120 characters to the left. The word search goes up to 256 characters and 8
// blanks on each side, so a long path is still found from either end.
const int kLineEndSearchChars = 120;
const int kWordSearchChars = 256;
const int kWordSearchBlanks = 8;

bool isPathBreak(QChar c)
{
    return c == QLatin1Char('\t') || c == QLatin1Char('|') ||
           c == QLatin1Char('<') || c == QLatin1Char('>') ||
           c == QLatin1Char(';');
}

bool isParen(QChar c)
{
    return c == QLatin1Char('(') || c == QLatin1Char(')');
}

// Ends a path in prose, but is rarely the last character of a name
bool isTrailingPunctuation(QChar c)
{
    switch (c.unicode()) {
    case '.': case ',': case ';': case ':': case '!': case '?':
    case ')': case ']': case '}': case '"': case '\'': case '`':
    case 0x201D: case 0x2019:
        return true;
    default:
        return false;
    }
}

const QRegularExpression& lineColumnSuffix()
{
    static const QRegularExpression rx(QLatin1String(":(\\d+)(?::(\\d+))?$"));
    return rx;
}

void parseLineColumn(const QString& run, QString& pathPart, int& line, int& column)
{
    pathPart = run;
    line = 1;
    column = 1;
    const QRegularExpressionMatch sm = lineColumnSuffix().match(run);
    if (sm.hasMatch()) {
        pathPart = run.left(sm.capturedStart());
        line = sm.captured(1).toInt();
        if (!sm.captured(2).isEmpty())
            column = sm.captured(2).toInt();
    }
}

} // namespace

bool FilePathFilter::findPathInLine(const QString& lineText, int column, const QString& workDir,
                                    bool acrossWords, LinePath& result)
{
    result = LinePath();
    QString text = lineText;
    while (text.endsWith(QLatin1Char(' ')))
        text.chop(1);
    if (text.isEmpty())
        return false;
    return acrossWords ? findPathAcrossWords(text, column, workDir, result)
                       : findPathToLineEnd(text, column, workDir, result);
}

// Every start up to 120 characters left of the pointer, always running to the
// end of the line. Kept as it was for sessions whose files are not on this Mac.
bool FilePathFilter::findPathToLineEnd(const QString& lineText, int adjustedColumn, const QString& workDir,
                                       LinePath& result)
{
    if (workDir.isEmpty())
        return false;

    const int end = lineText.length();
    const int startLimit = qMax(0, adjustedColumn - kLineEndSearchChars);
    bool found = false;

    // Keep scanning backward to find the longest valid path. A shorter relative
    // path (e.g. "Library/foo") may match before the full absolute path
    // ("/Users/.../Library/foo") when the cursor is on a wrapped continuation line.
    for (int start = qMin(adjustedColumn, end - 1); start >= startLimit; start--) {
        const QChar c = lineText.at(start);
        if (isPathBreak(c) || isParen(c))
            break;

        const QString candidate = lineText.mid(start, end - start).trimmed();
        if (candidate.length() < 2)
            continue;

        // Files require a dot (extension); directories require a '/' to avoid false positives
        bool hasDot = false;
        {
            const int dotPos = candidate.lastIndexOf(QLatin1Char('.'));
            hasDot = (dotPos >= 1 && dotPos < candidate.length() - 1);
        }
        const bool hasSlash = candidate.contains(QLatin1Char('/'));
        if (!hasDot && !hasSlash)
            continue;

        QString pathPart;
        int line, col;
        parseLineColumn(candidate, pathPart, line, col);

        // Strip trailing '/' for directory resolution
        QString cleanPath = pathPart;
        while (cleanPath.endsWith(QLatin1Char('/')))
            cleanPath.chop(1);

        QString resolved;
        if (QDir::isAbsolutePath(cleanPath))
            resolved = cleanPath;
        else
            resolved = QDir(workDir).absoluteFilePath(cleanPath);

        const QFileInfo fi(resolved);
        if (fi.isFile() || fi.isDir()) {
            int trimStart = start;
            while (trimStart < end && lineText.at(trimStart) == QLatin1Char(' '))
                trimStart++;
            result.path = resolved;
            result.text = candidate;
            result.start = trimStart;
            result.end = trimStart + candidate.length();
            result.line = line;
            result.column = col;
            result.isDir = fi.isDir();
            found = true;
        }
    }
    return found;
}

// Runs that start at any character left of the pointer and end at the end of
// one of the next words, or at the end of the line. The longest run that
// exists wins, so a path with spaces is found from any of its words.
bool FilePathFilter::findPathAcrossWords(const QString& text, int column, const QString& workDir,
                                         LinePath& result)
{
    const int len = text.length();
    if (column < 0)
        return false;

    // getCharacterPosition() rounds to the nearest cell boundary: column c is
    // the right half of cell c-1 or the left half of cell c. A run must hold
    // c when that is a word character, else c-1. Past the end of the text,
    // only runs to the end of the line are tried, as before.
    const bool onText = column <= len;
    const int anchor = (column < len && text.at(column) != QLatin1Char(' ')) ? column : column - 1;
    if (onText && anchor < 0)
        return false;
    const int top = onText ? anchor : len - 1;

    // Word ends at or right of the pointer, nearest first
    QList<int> wordEnds;
    if (onText) {
        int e = anchor;
        while (e < len && text.at(e) == QLatin1Char(' '))
            ++e;
        int words = 0;
        while (e < len) {
            bool stop = false;
            while (e < len && text.at(e) != QLatin1Char(' ')) {
                if (isPathBreak(text.at(e)))
                    stop = true;
                ++e;
            }
            if (e - anchor > kWordSearchChars)
                break;
            wordEnds.append(e);
            if (stop || ++words > kWordSearchBlanks)
                break;
            while (e < len && text.at(e) == QLatin1Char(' '))
                ++e;
        }
    }

    auto resolve = [&workDir](const QString& path) -> QString {
        const QString expanded = expandHome(path);
        if (QDir::isAbsolutePath(expanded))
            return expanded;
        if (workDir.isEmpty())
            return QString();
        return QDir(workDir).absoluteFilePath(expanded);
    };

    QHash<QString, bool> dirCache;
    auto isDir = [&dirCache](const QString& path) {
        const auto it = dirCache.constFind(path);
        if (it != dirCache.constEnd())
            return it.value();
        const bool dir = QFileInfo(path).isDir();
        dirCache.insert(path, dir);
        return dir;
    };

    bool found = false;

    // Tries one run. When the folder holding it does not exist, sets
    // parentMissing: no longer run from the same start can exist either.
    auto tryRun = [&](int start, const QString& run, bool& parentMissing) {
        if (found && run.length() <= result.text.length())
            return;
        const bool home = (run == QLatin1String("~"));
        if (run.length() < 2 && !home)
            return;
        // Files require a dot (extension); directories require a '/' to avoid false positives
        const int dotPos = run.lastIndexOf(QLatin1Char('.'));
        const bool hasDot = dotPos >= 1 && dotPos < run.length() - 1;
        if (!hasDot && !home && !run.contains(QLatin1Char('/')))
            return;

        QString pathPart;
        int line, col;
        parseLineColumn(run, pathPart, line, col);
        QString cleanPath = pathPart;
        while (cleanPath.endsWith(QLatin1Char('/')))
            cleanPath.chop(1);
        if (cleanPath.isEmpty())
            return;

        const int slash = cleanPath.lastIndexOf(QLatin1Char('/'));
        if (slash >= 0) {
            const QString parent = resolve(cleanPath.left(slash + 1));
            if (parent.isEmpty() || !isDir(parent)) {
                parentMissing = true;
                return;
            }
        }
        const QString resolved = resolve(cleanPath);
        if (resolved.isEmpty())
            return;
        const QFileInfo fi(resolved);
        if (!fi.isFile() && !fi.isDir())
            return;
        result.path = resolved;
        result.text = run;
        result.start = start;
        result.end = start + run.length();
        result.line = line;
        result.column = col;
        result.isDir = fi.isDir();
        found = true;
    };

    const int lineEndMin = qMax(0, column - kLineEndSearchChars);
    const int wordMin = qMax(0, top - kWordSearchChars);
    bool wordStarts = !wordEnds.isEmpty();
    bool lineEndStarts = true;
    int blanks = 0;
    bool inBlank = false;

    for (int s = top; s >= 0; --s) {
        const QChar c = text.at(s);
        if (isPathBreak(c))
            break;
        if (isParen(c)) {
            // The line end search stops here. The word search goes on, so
            // "Report (1).pdf" is found from either side of the parenthesis.
            lineEndStarts = false;
            inBlank = false;
            if (!wordStarts)
                break;
            continue;
        }
        if (c == QLatin1Char(' ')) {
            if (!inBlank && ++blanks > kWordSearchBlanks)
                wordStarts = false;
            inBlank = true;
            if (!wordStarts && !lineEndStarts)
                break;
            continue;
        }
        inBlank = false;
        if (s < wordMin)
            wordStarts = false;
        if (s < lineEndMin)
            lineEndStarts = false;
        if (!wordStarts && !lineEndStarts)
            break;

        bool parentMissing = false;
        bool lineEndTried = false;
        if (wordStarts) {
            for (int e : std::as_const(wordEnds)) {
                const QString run = text.mid(s, e - s);
                tryRun(s, run, parentMissing);
                int n = run.length();
                while (n > 0 && isTrailingPunctuation(run.at(n - 1)))
                    --n;
                if (!parentMissing && n > 0 && n < run.length() && run.at(n - 1) != QLatin1Char(' '))
                    tryRun(s, run.left(n), parentMissing);
                lineEndTried = (e == len);
                if (parentMissing)
                    break;
            }
        }
        if (lineEndStarts && !parentMissing && !lineEndTried)
            tryRun(s, text.mid(s, len - s), parentMissing);
    }
    return found;
}

namespace {

// How long findPathAcrossRows() keeps what it found at the end of a row: a
// file made since is found once this has passed. The entries come from the
// rows the pointer passed over in that time, a screenful or so.
const qint64 kRowEndCacheMs = 1000;
const int kRowEndCacheEntries = 256;

int leadingBlanks(const QString& s)
{
    int n = 0;
    while (n < s.length() && s.at(n) == QLatin1Char(' '))
        ++n;
    return n;
}

int textEnd(const QString& s)
{
    int n = s.length();
    while (n > 0 && s.at(n - 1) == QLatin1Char(' '))
        --n;
    return n;
}

} // namespace

// The longest existing path that runs from the end of rows[head] onto the
// rows after it. It does not depend on where the pointer is, so it is worked
// out once for all the columns of these rows (see RowEndCache).
bool FilePathFilter::findPathFromRowEnd(const QStringList& rows, int head, const QString& workDir,
                                        RowsPath& result)
{
    result = RowsPath();
    if (head < 0 || head + 1 >= rows.size())
        return false;
    const int firstEnd = textEnd(rows.at(head));
    if (firstEnd == 0)
        return false;
    const QString firstText = rows.at(head).left(firstEnd);
    // A path across the break holds the last character before it, so the
    // search is made from there.
    const int anchor = firstEnd - 1;
    if (isPathBreak(firstText.at(anchor)))
        return false;

    // A row after the head, without its indent or the blanks after it
    struct Part { int row = 0; int indent = 0; QString text; };
    auto partOf = [&rows](int row, Part& part) {
        const QString& s = rows.at(row);
        part.row = row;
        part.indent = leadingBlanks(s);
        part.text = s.mid(part.indent, textEnd(s) - part.indent);
        return !part.text.isEmpty() && !isPathBreak(part.text.at(0));
    };

    // The row's end names an existing file or folder by itself: it is kept
    // as it is, whatever a join would make. Asked only once a join is found,
    // as the longest run wins and may hide a shorter one ending at the break.
    auto headIsPath = [&]() {
        LinePath own;
        return findPathInLine(firstText, anchor, workDir, true, own);
    };

    auto take = [&](const LinePath& m, const QVector<Part>& parts, const QVector<int>& joins) {
        result.path = m;
        result.spans.append({head, m.start, firstEnd});
        int at = firstEnd;
        for (int i = 0; i < parts.size(); ++i) {
            at += joins.at(i);
            const int end = qMin(m.end, at + int(parts.at(i).text.length()));
            if (end <= at)
                break;
            result.spans.append({parts.at(i).row, parts.at(i).indent, parts.at(i).indent + (end - at)});
            at += parts.at(i).text.length();
        }
    };

    // The space the program dropped at the break, or none: a word too long
    // for the row is broken inside it.
    const QString joins[] = { QStringLiteral(" "), QString() };
    LinePath m;

    Part second;
    if (!partOf(head + 1, second))
        return false;
    for (const QString& join : joins) {
        if (!findPathInLine(firstText + join + second.text, anchor, workDir, true, m))
            continue;
        if (m.end <= firstEnd || headIsPath())
            return false;
        take(m, {second}, {int(join.length())});
        return true;
    }

    // Over three rows the middle one is path from end to end: it holds a '/'
    // and no more blanks than the word search crosses. That keeps prose from
    // being searched again with a third row.
    Part third;
    if (maxPathRows < 3 || head + 2 >= rows.size()
        || !second.text.contains(QLatin1Char('/'))
        || second.text.count(QLatin1Char(' ')) > kWordSearchBlanks
        || !partOf(head + 2, third))
        return false;
    for (const QString& join1 : joins) {
        const int secondEnd = firstEnd + join1.length() + second.text.length();
        for (const QString& join2 : joins) {
            if (!findPathInLine(firstText + join1 + second.text + join2 + third.text, anchor, workDir,
                                true, m))
                continue;
            if (m.end <= firstEnd)
                return false;
            // Ends on the second row: the search over two rows above did not
            // take it, so it is not taken here either
            if (m.end <= secondEnd)
                continue;
            // Nor is the second row's end extended when it names a path by
            // itself, as when the search starts on that row
            LinePath own;
            if (headIsPath() || findPathInLine(second.text, second.text.length() - 1, workDir, true, own))
                return false;
            take(m, {second, third}, {int(join1.length()), int(join2.length())});
            return true;
        }
    }
    return false;
}

bool FilePathFilter::findPathAcrossRows(const QStringList& rows, int row, int column, const QString& workDir,
                                        RowsPath& result, RowEndCache* cache)
{
    result = RowsPath();
    if (row < 0 || row >= rows.size() || column < 0)
        return false;

    // The character under the pointer, as findPathAcrossWords() takes it:
    // column is the right half of cell column-1 or the left half of cell
    // column, and past the end of the text it is the last character.
    const QString& here = rows.at(row);
    const int hereEnd = textEnd(here);
    if (hereEnd == 0)
        return false;
    const int at = column >= hereEnd ? hereEnd - 1
                 : (here.at(column) != QLatin1Char(' ') ? column : column - 1);
    if (at < 0)
        return false;

    auto fromRowEnd = [&](int head, RowsPath& path) {
        if (!cache)
            return findPathFromRowEnd(rows, head, workDir, path);
        if (!cache->_clock.isValid())
            cache->_clock.start();
        const qint64 now = cache->_clock.elapsed();
        if (cache->_entries.size() >= kRowEndCacheEntries) {
            cache->_entries.removeIf([now](QHash<QString, RowEndCache::Entry>::iterator e) {
                return now - e->at > kRowEndCacheMs;
            });
            if (cache->_entries.size() >= kRowEndCacheEntries)
                cache->_entries.clear();
        }
        // The folder and every row the search may read, each with its length
        // so no two lists of rows make the same key
        QString key = workDir;
        for (int r = head; r < qMin(int(rows.size()), head + maxPathRows); ++r)
            key += QLatin1Char('\n') + QString::number(rows.at(r).length()) + QLatin1Char(':') + rows.at(r);
        // Kept with rows counted from the head, as the next call may be given
        // the same rows at other places in its list
        auto it = cache->_entries.find(key);
        if (it == cache->_entries.end() || now - it->at > kRowEndCacheMs) {
            RowEndCache::Entry entry;
            entry.found = findPathFromRowEnd(rows, head, workDir, entry.path);
            entry.at = now;
            for (RowSpan& span : entry.path.spans)
                span.row -= head;
            it = cache->_entries.insert(key, entry);
        }
        path = it->path;
        for (RowSpan& span : path.spans)
            span.row += head;
        return it->found;
    };

    // Every row that may start a path reaching the pointer's row
    bool found = false;
    for (int head = qMax(0, row - (maxPathRows - 1)); head <= row && head + 1 < rows.size(); ++head) {
        RowsPath path;
        if (!fromRowEnd(head, path))
            continue;
        for (const RowSpan& span : std::as_const(path.spans)) {
            if (span.row != row || at < span.start || at >= span.end)
                continue;
            if (!found || path.path.text.length() > result.path.text.length()) {
                result = path;
                found = true;
            }
            break;
        }
    }
    return found;
}

void FilePathFilter::HotSpot::activate(const QString& action)
{
    QString path = filePath();
    if (path.isEmpty())
        return;

    if (action == QLatin1String("copy-action")) {
        QApplication::clipboard()->setText(path);
        return;
    }

    // Resolve ~ and relative paths
    QString resolvedPath = FilePathFilter::expandHome(path);
    if (!QDir::isAbsolutePath(resolvedPath) && !_workingDir.isEmpty()) {
        resolvedPath = QDir(_workingDir).absoluteFilePath(resolvedPath);
    }

    if (QFileInfo(resolvedPath).isDir()) {
        FilePathFilter::openFolder(resolvedPath);
        return;
    }

    FilePathFilter::openInEditor(resolvedPath, lineNumber(), columnNumber(), _editorCommand);
}

//#include "Filter.moc"
