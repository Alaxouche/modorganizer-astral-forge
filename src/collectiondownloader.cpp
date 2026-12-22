#include "collectiondownloader.h"
#include "collectionexport.h"

#include "apiuseraccount.h"
#include "downloadmanager.h"
#include "modinfo.h"
#include "nexusinterface.h"
#include "organizercore.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QTextBrowser>
#include <QUrl>
#include <QVBoxLayout>
#include <iplugingame.h>
#include <log.h>
#include <utility.h>

#include <algorithm>
#include <map>
#include <tuple>

using namespace MOBase;

namespace
{

constexpr int PageSize      = 24;
constexpr int MaxInFlight   = 4;
constexpr int CardWidth     = 292;  // smallest width of a card
constexpr int CardText      = 128;  // height of a card under its picture
constexpr int CardHeight    = 286;
constexpr qint64 ScanPeriod = 3000;

QString compactNumber(qint64 n)
{
  if (n >= 1000000) {
    return QString::number(n / 1000000.0, 'f', 1) + "M";
  }
  if (n >= 10000) {
    return QString::number(n / 1000) + "k";
  }
  if (n >= 1000) {
    return QString::number(n / 1000.0, 'f', 1) + "k";
  }
  return QString::number(n);
}

QString duration(qint64 seconds)
{
  if (seconds >= 3600) {
    return QString("%1 h %2 min").arg(seconds / 3600).arg((seconds % 3600) / 60);
  }
  if (seconds >= 60) {
    return QString("%1 min").arg(seconds / 60);
  }
  return QString("%1 s").arg(seconds);
}

// a collection drawn as a card: picture on top, then name, author and numbers
class CardDelegate : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

  QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
  {
    return m_Size;
  }

  // widens the cards so that the columns fill the view; true when the size changed
  bool fit(int viewWidth)
  {
    const int columns = std::max(1, viewWidth / CardWidth);
    const int width   = std::max(CardWidth, viewWidth / columns);
    const QSize size(width, (width - 12) * 9 / 16 + 6 + CardText);
    if (size == m_Size) {
      return false;
    }
    m_Size = size;
    return true;
  }

  void paint(QPainter* p, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    const auto* model          = static_cast<const CollectionCardModel*>(index.model());
    const CollectionSummary& c = model->at(index.row());
    const QPalette& pal        = option.palette;

    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    p->setRenderHint(QPainter::SmoothPixmapTransform);

    const QRectF card = QRectF(option.rect).adjusted(6, 6, -6, -6);
    QPainterPath shape;
    shape.addRoundedRect(card, 6, 6);

    const bool hover = option.state & QStyle::State_MouseOver;
    p->fillPath(shape, pal.color(hover ? QPalette::AlternateBase : QPalette::Base));

    // picture, cropped to fill the top of the card
    const QRectF imageRect(card.left(), card.top(), card.width(),
                           card.width() * 9 / 16);
    p->save();
    p->setClipPath(shape);
    const QPixmap picture = model->client().image(c.imageUrl);
    if (picture.isNull()) {
      p->fillRect(imageRect, pal.color(QPalette::Mid));
    } else {
      const QSize scaled = picture.size().scaled(imageRect.size().toSize(),
                                                 Qt::KeepAspectRatioByExpanding);
      const QRectF source((scaled.width() - imageRect.width()) / 2.0 * picture.width() /
                              scaled.width(),
                          (scaled.height() - imageRect.height()) / 2.0 *
                              picture.height() / scaled.height(),
                          imageRect.width() * picture.width() / scaled.width(),
                          imageRect.height() * picture.height() / scaled.height());
      p->drawPixmap(imageRect, picture, source);
    }
    p->restore();

    if (c.adult) {
      const QRectF badge(imageRect.right() - 44, imageRect.top() + 8, 36, 20);
      QPainterPath path;
      path.addRoundedRect(badge, 4, 4);
      p->fillPath(path, QColor(200, 40, 40));
      p->setPen(Qt::white);
      p->drawText(badge, Qt::AlignCenter, "18+");
    }

    const qreal x = card.left() + 10;
    const qreal w = card.width() - 20;
    qreal y       = imageRect.bottom() + 8;

    QFont nameFont = option.font;
    nameFont.setBold(true);
    nameFont.setPointSizeF(nameFont.pointSizeF() + 1.5);
    const QFontMetricsF nameMetrics(nameFont);
    p->setFont(nameFont);
    p->setPen(pal.color(QPalette::Text));
    p->drawText(QRectF(x, y, w, nameMetrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                nameMetrics.elidedText(c.name, Qt::ElideRight, w));
    y += nameMetrics.height() + 2;

    const QFontMetricsF metrics(option.font);
    const qreal line = metrics.height();
    p->setFont(option.font);

    QColor dim = pal.color(QPalette::Text);
    dim.setAlphaF(0.65);
    p->setPen(dim);
    QString byline = QObject::tr("by %1").arg(c.author);
    if (!c.category.isEmpty()) {
      byline += "  \u00b7  " + c.category;
    }
    p->drawText(QRectF(x, y, w, line), Qt::AlignLeft | Qt::AlignVCenter,
                metrics.elidedText(byline, Qt::ElideRight, w));
    y += line + 8;

    p->setPen(pal.color(QPalette::Text));
    const QString mods = QObject::tr("%1 mods").arg(c.modCount) + "  \u00b7  " +
                         localizedByteSize(c.totalSize) + "  \u00b7  " +
                         QObject::tr("rev. %1").arg(c.revision);
    p->drawText(QRectF(x, y, w, line), Qt::AlignLeft | Qt::AlignVCenter,
                metrics.elidedText(mods, Qt::ElideRight, w));
    y += line + 2;

    p->setPen(dim);
    QString stats = QObject::tr("%1 endorsements").arg(compactNumber(c.endorsements)) +
                    "  \u00b7  " +
                    QObject::tr("%1 downloads").arg(compactNumber(c.downloads));
    if (c.rating > 0) {
      stats += "  \u00b7  " + QString::number(qRound(c.rating)) + "%";
    }
    p->drawText(QRectF(x, y, w, line), Qt::AlignLeft | Qt::AlignVCenter,
                metrics.elidedText(stats, Qt::ElideRight, w));

    QPen border(pal.color(hover ? QPalette::Highlight : QPalette::Mid));
    border.setWidthF(hover ? 2 : 1);
    p->setPen(border);
    p->setBrush(Qt::NoBrush);
    p->drawPath(shape);

    p->restore();
  }

private:
  QSize m_Size{CardWidth, CardHeight};
};

// the cards, as wide as the view allows
class CardView : public QListView
{
public:
  CardView(CardDelegate* delegate) : m_Delegate(delegate)
  {
    m_Delegate->setParent(this);
    setItemDelegate(m_Delegate);
  }

protected:
  void resizeEvent(QResizeEvent* event) override
  {
    QListView::resizeEvent(event);
    if (m_Delegate->fit(viewport()->width() - 1)) {
      scheduleDelayedItemsLayout();
    }
  }

private:
  CardDelegate* m_Delegate;
};

// the status column: a progress bar while a file downloads
class StatusDelegate : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

  void paint(QPainter* p, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    const auto status = static_cast<CollectionFileModel::Status>(
        index.data(CollectionFileModel::StatusRole).toInt());
    if (status != CollectionFileModel::Status::Downloading &&
        status != CollectionFileModel::Status::Paused) {
      QStyledItemDelegate::paint(p, option, index);
      return;
    }

    QStyleOptionProgressBar bar;
    bar.rect          = option.rect.adjusted(2, 2, -2, -2);
    bar.minimum       = 0;
    bar.maximum       = 100;
    bar.progress      = index.data(CollectionFileModel::PercentRole).toInt();
    bar.text          = index.data(Qt::DisplayRole).toString();
    bar.textVisible   = true;
    bar.textAlignment = Qt::AlignCenter;
    bar.state         = option.state | QStyle::State_Horizontal;
    bar.palette       = option.palette;
    QApplication::style()->drawControl(QStyle::CE_ProgressBar, &bar, p);
  }
};

bool isDone(CollectionFileModel::Status s)
{
  using S = CollectionFileModel::Status;
  return s == S::Downloaded || s == S::Installing || s == S::Installed;
}

bool isActive(CollectionFileModel::Status s)
{
  using S = CollectionFileModel::Status;
  return s == S::Queued || s == S::Requesting || s == S::Browser ||
         s == S::Downloading || s == S::Paused || s == S::Installing;
}

bool canAsk(CollectionFileModel::Status s)
{
  using S = CollectionFileModel::Status;
  return s == S::Missing || s == S::Failed || s == S::Queued;
}

}  // namespace

// ---------------------------------------------------------------------------------
// CollectionCardModel

CollectionCardModel::CollectionCardModel(NexusCollections& client, QObject* parent)
    : QAbstractListModel(parent), m_Client(client)
{
  connect(&m_Client, &NexusCollections::imageReady, this,
          &CollectionCardModel::imageReady);
}

int CollectionCardModel::rowCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : static_cast<int>(m_List.size());
}

QVariant CollectionCardModel::data(const QModelIndex& index, int role) const
{
  if (!index.isValid() || index.row() >= rowCount()) {
    return {};
  }
  const CollectionSummary& c = m_List[index.row()];
  switch (role) {
  case Qt::DisplayRole:
    return c.name;
  case Qt::ToolTipRole:
    return Qt::convertFromPlainText(c.summary);
  default:
    return {};
  }
}

void CollectionCardModel::clear()
{
  beginResetModel();
  m_List.clear();
  endResetModel();
}

void CollectionCardModel::append(const std::vector<CollectionSummary>& list)
{
  if (list.empty()) {
    return;
  }
  const int first = rowCount();
  beginInsertRows({}, first, first + static_cast<int>(list.size()) - 1);
  m_List.insert(m_List.end(), list.begin(), list.end());
  endInsertRows();
}

void CollectionCardModel::imageReady(const QString& url)
{
  for (int i = 0; i < rowCount(); ++i) {
    if (m_List[i].imageUrl == url) {
      emit dataChanged(index(i), index(i));
    }
  }
}

// ---------------------------------------------------------------------------------
// CollectionFileModel

int CollectionFileModel::rowCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : static_cast<int>(m_Rows.size());
}

int CollectionFileModel::columnCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : ColCount;
}

QString CollectionFileModel::statusText(Status status)
{
  switch (status) {
  case Status::Skipped:
    return tr("Skipped");
  case Status::Missing:
    return tr("Not downloaded");
  case Status::Queued:
    return tr("Queued");
  case Status::Requesting:
    return tr("Asking Nexus");
  case Status::Browser:
    return tr("Waiting for the browser");
  case Status::Downloading:
    return tr("Downloading");
  case Status::Paused:
    return tr("Paused");
  case Status::Failed:
    return tr("Failed");
  case Status::Downloaded:
    return tr("Downloaded");
  case Status::Installing:
    return tr("Installing");
  case Status::Installed:
    return tr("Installed");
  }
  return {};
}

QVariant CollectionFileModel::data(const QModelIndex& index, int role) const
{
  if (!index.isValid() || index.row() >= rowCount()) {
    return {};
  }
  const Row& row = m_Rows[index.row()];

  if (role == StatusRole) {
    return static_cast<int>(row.status);
  }
  if (role == PercentRole) {
    return row.percent;
  }

  switch (index.column()) {
  case ColMod:
    if (role == Qt::DisplayRole) {
      return row.file.modName;
    } else if (role == Qt::CheckStateRole) {
      return row.selected ? Qt::Checked : Qt::Unchecked;
    } else if (role == Qt::ToolTipRole) {
      return Qt::convertFromPlainText(
          tr("%1 by %2\nDouble-click to open its page on Nexus")
              .arg(row.file.modName, row.file.author));
    } else if (role == SortRole) {
      return row.file.modName.toLower();
    }
    break;

  case ColFile:
    if (role == Qt::DisplayRole) {
      return row.file.optional ? tr("%1 (optional)").arg(row.file.fileName)
                               : row.file.fileName;
    } else if (role == Qt::ToolTipRole) {
      return Qt::convertFromPlainText(row.file.uri);
    } else if (role == SortRole) {
      return row.file.fileName.toLower();
    }
    break;

  case ColVersion:
    if (role == Qt::DisplayRole || role == SortRole) {
      return row.file.version;
    }
    break;

  case ColSize:
    if (role == Qt::DisplayRole) {
      return localizedByteSize(row.file.size);
    } else if (role == SortRole) {
      return row.file.size;
    } else if (role == Qt::TextAlignmentRole) {
      return QVariant(Qt::AlignRight | Qt::AlignVCenter);
    }
    break;

  case ColStatus:
    if (role == Qt::DisplayRole) {
      if (row.status == Status::Downloading && !row.detail.isEmpty()) {
        return row.detail;
      }
      if (row.status == Status::Paused) {
        return tr("Paused - %1%").arg(row.percent);
      }
      return row.detail.isEmpty() ? statusText(row.status)
                                  : statusText(row.status) + " - " + row.detail;
    } else if (role == SortRole) {
      return static_cast<int>(row.status);
    } else if (role == Qt::ForegroundRole) {
      switch (row.status) {
      case Status::Failed:
        return QColor(220, 75, 75);
      case Status::Downloaded:
        return QColor(70, 140, 225);
      case Status::Installed:
        return QColor(80, 175, 85);
      default:
        break;
      }
    }
    break;
  }

  return {};
}

QVariant CollectionFileModel::headerData(int section, Qt::Orientation orientation,
                                         int role) const
{
  if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
    return {};
  }
  switch (section) {
  case ColMod:
    return tr("Mod");
  case ColFile:
    return tr("File");
  case ColVersion:
    return tr("Version");
  case ColSize:
    return tr("Size");
  case ColStatus:
    return tr("Status");
  }
  return {};
}

Qt::ItemFlags CollectionFileModel::flags(const QModelIndex& index) const
{
  Qt::ItemFlags f = QAbstractTableModel::flags(index);
  if (index.column() == ColMod) {
    f |= Qt::ItemIsUserCheckable;
  }
  return f;
}

bool CollectionFileModel::setData(const QModelIndex& index, const QVariant& value,
                                  int role)
{
  if (!index.isValid() || index.column() != ColMod || role != Qt::CheckStateRole) {
    return false;
  }
  Row& row     = m_Rows[index.row()];
  row.selected = value.toInt() == Qt::Checked;
  if (!row.selected && row.status == Status::Missing) {
    row.status = Status::Skipped;
  } else if (row.selected && row.status == Status::Skipped) {
    row.status = Status::Missing;
  }
  emit dataChanged(this->index(index.row(), 0), this->index(index.row(), ColCount - 1));
  return true;
}

void CollectionFileModel::reset(std::vector<Row> rows)
{
  beginResetModel();
  m_Rows = std::move(rows);
  endResetModel();
}

void CollectionFileModel::rowChanged(int row)
{
  emit dataChanged(index(row, 0), index(row, ColCount - 1));
}

void CollectionFileModel::rowsChanged()
{
  if (!m_Rows.empty()) {
    emit dataChanged(index(0, 0), index(rowCount() - 1, ColCount - 1));
  }
}

// ---------------------------------------------------------------------------------
// CollectionFileFilter

void CollectionFileFilter::setShow(Show show)
{
  m_Show = show;
  invalidateFilter();
}

void CollectionFileFilter::setText(const QString& text)
{
  m_Text = text.trimmed();
  invalidateFilter();
}

bool CollectionFileFilter::filterAcceptsRow(int row, const QModelIndex&) const
{
  const auto* model = static_cast<const CollectionFileModel*>(sourceModel());
  const auto& r     = model->rows()[row];

  switch (m_Show) {
  case Show::All:
    break;
  case Show::Missing:
    if (r.status != CollectionFileModel::Status::Missing) {
      return false;
    }
    break;
  case Show::Active:
    if (!isActive(r.status)) {
      return false;
    }
    break;
  case Show::Done:
    if (!isDone(r.status)) {
      return false;
    }
    break;
  case Show::Failed:
    if (r.status != CollectionFileModel::Status::Failed) {
      return false;
    }
    break;
  }

  if (m_Text.isEmpty()) {
    return true;
  }
  return r.file.modName.contains(m_Text, Qt::CaseInsensitive) ||
         r.file.fileName.contains(m_Text, Qt::CaseInsensitive) ||
         r.file.author.contains(m_Text, Qt::CaseInsensitive);
}

// ---------------------------------------------------------------------------------
// CollectionDownloader

CollectionDownloader::CollectionDownloader(OrganizerCore& core, QWidget* parent)
    : QWidget(parent, Qt::Window), m_Core(core)
{
  setWindowTitle(tr("Collection Downloader"));
  setWindowIcon(QIcon(":/MO/gui/resources/collections.png"));
  resize(1180, 800);

  m_Pages = new QStackedWidget(this);
  m_Pages->addWidget(createBrowsePage());
  m_Pages->addWidget(createDetailPage());

  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->addWidget(m_Pages);

  connect(&m_Client, &NexusCollections::searchDone, this,
          &CollectionDownloader::onSearchDone);
  connect(&m_Client, &NexusCollections::searchFailed, this, [this](const QString& e) {
    m_Loading = false;
    m_BrowseStatus->setText(tr("Nexus did not answer: %1").arg(e));
  });
  connect(&m_Client, &NexusCollections::revisionDone, this,
          &CollectionDownloader::onRevisionDone);
  connect(&m_Client, &NexusCollections::revisionFailed, this, [this](const QString& e) {
    m_Name->setText(tr("This collection could not be loaded"));
    m_Byline->setText(e);
  });
  connect(&m_Client, &NexusCollections::imageReady, this, [this](const QString& url) {
    if (url == m_Revision.collection.imageUrl) {
      updatePicture();
    }
  });
  connect(&NexusInterface::instance(), &NexusInterface::requestsChanged, this, [this] {
    updateAccount();
  });

  m_SearchDelay.setSingleShot(true);
  m_SearchDelay.setInterval(400);
  connect(&m_SearchDelay, &QTimer::timeout, this, &CollectionDownloader::startSearch);

  m_Poll.setInterval(500);
  connect(&m_Poll, &QTimer::timeout, this, &CollectionDownloader::poll);

  // names and errors come from Nexus
  for (QLabel* label : {m_Name, m_Byline, m_BrowseStatus}) {
    label->setTextFormat(Qt::PlainText);
  }

  m_Clock.start();
  updateAccount();
  QTimer::singleShot(0, this, &CollectionDownloader::startSearch);
}

QString CollectionDownloader::domain() const
{
  const IPluginGame* game = m_Core.managedGame();
  if (game == nullptr) {
    return {};
  }
  const QString nexus = game->gameNexusName();
  return nexus.isEmpty() ? game->gameShortName().toLower() : nexus;
}

QString CollectionDownloader::gameName() const
{
  const IPluginGame* game = m_Core.managedGame();
  return game ? game->gameName() : QString();
}

QWidget* CollectionDownloader::createBrowsePage()
{
  auto* page = new QWidget;

  m_BrowseTitle   = new QLabel(tr("Collections for %1").arg(gameName()));
  QFont titleFont = m_BrowseTitle->font();
  titleFont.setPointSizeF(titleFont.pointSizeF() + 5);
  titleFont.setBold(true);
  m_BrowseTitle->setFont(titleFont);

  m_Search = new QLineEdit;
  m_Search->setPlaceholderText(tr("Search collections"));
  m_Search->setClearButtonEnabled(true);
  connect(m_Search, &QLineEdit::textChanged, this, [this] {
    m_SearchDelay.start();
  });

  m_Sort = new QComboBox;
  m_Sort->addItem(tr("Most endorsed"), int(NexusCollections::Sort::Endorsements));
  m_Sort->addItem(tr("Most downloaded"), int(NexusCollections::Sort::Downloads));
  m_Sort->addItem(tr("Recently updated"), int(NexusCollections::Sort::Updated));
  m_Sort->addItem(tr("Highest rated"), int(NexusCollections::Sort::Rating));
  m_Sort->addItem(tr("Newest"), int(NexusCollections::Sort::Created));
  connect(m_Sort, &QComboBox::currentIndexChanged, this,
          &CollectionDownloader::startSearch);

  m_Adult = new QCheckBox(tr("Adult content"));
  connect(m_Adult, &QCheckBox::toggled, this, &CollectionDownloader::startSearch);

  m_BrowseStatus = new QLabel;

  auto* bar = new QHBoxLayout;
  bar->addWidget(m_Search, 1);
  bar->addWidget(m_Sort);
  bar->addWidget(m_Adult);
  auto* openButton = new QPushButton(tr("Open a file..."));
  openButton->setToolTip(tr("Opens a collection file someone gave you"));
  connect(openButton, &QPushButton::clicked, this, [this] {
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Open a collection file"), {},
        tr("Collections (*.zip *.7z *.json);;All files (*)"));
    if (!path.isEmpty()) {
      openFile(path);
    }
  });
  bar->addWidget(openButton);

  m_CardModel = new CollectionCardModel(m_Client, this);
  m_Cards     = new CardView(new CardDelegate);
  m_Cards->setModel(m_CardModel);
  m_Cards->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
  m_Cards->setViewMode(QListView::IconMode);
  m_Cards->setResizeMode(QListView::Adjust);
  m_Cards->setMovement(QListView::Static);
  m_Cards->setUniformItemSizes(true);
  m_Cards->setWrapping(true);
  m_Cards->setSpacing(0);
  m_Cards->setMouseTracking(true);
  m_Cards->setSelectionMode(QAbstractItemView::NoSelection);
  m_Cards->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  m_Cards->verticalScrollBar()->setSingleStep(30);
  m_Cards->setFrameShape(QFrame::NoFrame);
  m_Cards->setCursor(Qt::PointingHandCursor);
  connect(m_Cards, &QListView::clicked, this, [this](const QModelIndex& index) {
    const CollectionSummary& c = m_CardModel->at(index.row());
    openCollection(c.slug, c.revision);
  });
  connect(m_Cards->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int v) {
    if (v >= m_Cards->verticalScrollBar()->maximum() - CardHeight * 2) {
      loadMore();
    }
  });

  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(14, 12, 14, 8);
  layout->addWidget(m_BrowseTitle);
  layout->addLayout(bar);
  layout->addWidget(m_Cards, 1);
  layout->addWidget(m_BrowseStatus);
  return page;
}

QWidget* CollectionDownloader::createDetailPage()
{
  auto* page = new QWidget;

  auto* back = new QPushButton(tr("Back to collections"));
  back->setIcon(style()->standardIcon(QStyle::SP_ArrowBack));
  connect(back, &QPushButton::clicked, this, [this] {
    m_Pages->setCurrentIndex(0);
    if (m_CardModel->rowCount() == 0 && !m_Loading) {
      startSearch();
    }
  });

  auto* nexus = new QPushButton(tr("Open on Nexus"));
  nexus->setIcon(QIcon(":/MO/gui/resources/internet-web-browser.png"));
  connect(nexus, &QPushButton::clicked, this, [this] {
    if (!m_Revision.collection.slug.isEmpty()) {
      QDesktopServices::openUrl(QUrl(
          NexusCollections::collectionPageUrl(domain(), m_Revision.collection.slug)));
    }
  });

  auto* top = new QHBoxLayout;
  top->addWidget(back);
  top->addStretch(1);
  top->addWidget(nexus);

  m_Picture = new QLabel;
  m_Picture->setFixedSize(320, 180);
  m_Picture->setAlignment(Qt::AlignCenter);

  m_Name         = new QLabel;
  QFont nameFont = m_Name->font();
  nameFont.setPointSizeF(nameFont.pointSizeF() + 6);
  nameFont.setBold(true);
  m_Name->setFont(nameFont);
  m_Name->setWordWrap(true);

  m_Byline = new QLabel;
  m_Byline->setWordWrap(true);

  m_Summary = new QTextBrowser;
  m_Summary->setOpenExternalLinks(true);
  m_Summary->setFrameShape(QFrame::NoFrame);
  m_Summary->setMaximumHeight(110);

  auto* note = new QLabel(
      tr("MO2 downloads and installs the files of the collection. The mod order, "
         "installer choices and load order the author picked are not applied."));
  note->setWordWrap(true);
  QFont noteFont = note->font();
  noteFont.setItalic(true);
  note->setFont(noteFont);

  auto* text = new QVBoxLayout;
  text->addWidget(m_Name);
  text->addWidget(m_Byline);
  text->addWidget(m_Summary, 1);
  text->addWidget(note);

  auto* header = new QHBoxLayout;
  header->addWidget(m_Picture, 0, Qt::AlignTop);
  header->addLayout(text, 1);

  m_Account = new QLabel;
  m_Account->setWordWrap(true);

  m_Download = new QPushButton;
  m_Download->setIcon(QIcon(":/MO/gui/resources/collections.png"));
  connect(m_Download, &QPushButton::clicked, this,
          &CollectionDownloader::toggleDownload);

  m_Install = new QPushButton(tr("Install downloaded"));
  m_Install->setIcon(QIcon(":/MO/gui/resources/system-installer.png"));
  connect(m_Install, &QPushButton::clicked, this, [this] {
    if (m_Installing) {
      m_StopInstall = true;
      m_Install->setText(tr("Stopping after this one"));
    } else {
      installDownloaded();
    }
  });

  m_OpenNext = new QPushButton(tr("Open the page again"));
  connect(m_OpenNext, &QPushButton::clicked, this, [this] {
    if (m_BrowserRow >= 0) {
      const auto& f = m_FileModel->rows()[m_BrowserRow].file;
      QDesktopServices::openUrl(
          QUrl(NexusCollections::filePageUrl(domain(), f.modId, f.fileId)));
    }
  });
  m_Skip = new QPushButton(tr("Skip this file"));
  connect(m_Skip, &QPushButton::clicked, this, &CollectionDownloader::skipCurrent);

  m_AutoInstall = new QCheckBox(tr("Install each file once downloaded"));

  m_Optional = new QCheckBox(tr("Include optional files"));
  connect(m_Optional, &QCheckBox::toggled, this, [this](bool on) {
    for (auto& row : m_FileModel->rows()) {
      if (row.file.optional) {
        row.selected = on;
      }
    }
    poll();
  });

  auto* actions = new QHBoxLayout;
  actions->addWidget(m_Download);
  actions->addWidget(m_Install);
  actions->addWidget(m_OpenNext);
  actions->addWidget(m_Skip);
  actions->addSpacing(12);
  actions->addWidget(m_AutoInstall);
  actions->addWidget(m_Optional);
  actions->addStretch(1);

  m_Overall = new QProgressBar;
  m_Overall->setRange(0, 1000);
  m_Overall->setTextVisible(false);
  m_Overall->setFixedHeight(10);
  m_Totals = new QLabel;

  m_Show = new QComboBox;
  m_Show->addItem(tr("All files"), int(CollectionFileFilter::Show::All));
  m_Show->addItem(tr("Not downloaded"), int(CollectionFileFilter::Show::Missing));
  m_Show->addItem(tr("In progress"), int(CollectionFileFilter::Show::Active));
  m_Show->addItem(tr("Done"), int(CollectionFileFilter::Show::Done));
  m_Show->addItem(tr("Failed"), int(CollectionFileFilter::Show::Failed));
  m_FileSearch = new QLineEdit;
  m_FileSearch->setPlaceholderText(tr("Filter files"));
  m_FileSearch->setClearButtonEnabled(true);

  auto* filters = new QHBoxLayout;
  filters->addWidget(m_Totals, 1);
  filters->addWidget(m_Show);
  filters->addWidget(m_FileSearch);

  m_FileModel  = new CollectionFileModel(this);
  m_FileFilter = new CollectionFileFilter(this);
  m_FileFilter->setSourceModel(m_FileModel);
  m_FileFilter->setSortRole(CollectionFileModel::SortRole);
  m_FileFilter->setSortCaseSensitivity(Qt::CaseInsensitive);
  connect(m_Show, &QComboBox::currentIndexChanged, this, [this] {
    m_FileFilter->setShow(
        static_cast<CollectionFileFilter::Show>(m_Show->currentData().toInt()));
  });
  connect(m_FileSearch, &QLineEdit::textChanged, m_FileFilter,
          &CollectionFileFilter::setText);

  m_Files = new QTableView;
  m_Files->setModel(m_FileFilter);
  m_Files->setItemDelegateForColumn(CollectionFileModel::ColStatus,
                                    new StatusDelegate(m_Files));
  m_Files->setSortingEnabled(true);
  m_Files->sortByColumn(-1, Qt::AscendingOrder);
  m_Files->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_Files->setAlternatingRowColors(true);
  m_Files->setWordWrap(false);
  m_Files->verticalHeader()->hide();
  m_Files->verticalHeader()->setDefaultSectionSize(m_Files->fontMetrics().height() + 8);
  m_Files->horizontalHeader()->setSectionResizeMode(CollectionFileModel::ColMod,
                                                    QHeaderView::Stretch);
  m_Files->horizontalHeader()->setSectionResizeMode(CollectionFileModel::ColFile,
                                                    QHeaderView::Stretch);
  m_Files->setColumnWidth(CollectionFileModel::ColVersion, 90);
  m_Files->setColumnWidth(CollectionFileModel::ColSize, 90);
  m_Files->setColumnWidth(CollectionFileModel::ColStatus, 260);
  connect(m_Files, &QTableView::doubleClicked, this, [this](const QModelIndex& index) {
    const int row = m_FileFilter->mapToSource(index).row();
    if (row >= 0) {
      const auto& f = m_FileModel->rows()[row].file;
      QDesktopServices::openUrl(
          QUrl(NexusCollections::filePageUrl(domain(), f.modId, f.fileId)));
    }
  });

  m_ExternalsTitle = new QLabel(
      tr("Files from outside Nexus (double-click: direct links download in MO2, the "
         "others open in the browser)"));
  m_Externals = new QListWidget;
  m_Externals->setMaximumHeight(90);
  connect(m_Externals, &QListWidget::itemDoubleClicked, this,
          [this](QListWidgetItem* item) {
            const int i = item->data(Qt::UserRole).toInt();
            if (i < 0 || i >= static_cast<int>(m_Revision.externals.size())) {
              return;
            }
            const CollectionExternal& e = m_Revision.externals[i];

            // written by the author of the collection: web links only
            const QString scheme = QUrl(e.url).scheme().toLower();
            if (scheme != "http" && scheme != "https") {
              log::warn("collections: '{}' is not a web link, not opened", e.url);
              return;
            }
            if (e.type.compare("direct", Qt::CaseInsensitive) == 0) {
              m_Core.downloadManager()->startDownloadURLs({e.url});
            } else {
              QDesktopServices::openUrl(QUrl(e.url));
            }
          });

  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(14, 10, 14, 10);
  layout->addLayout(top);
  layout->addLayout(header);
  layout->addWidget(m_Account);
  layout->addLayout(actions);
  layout->addWidget(m_Overall);
  layout->addLayout(filters);
  layout->addWidget(m_Files, 1);
  layout->addWidget(m_ExternalsTitle);
  layout->addWidget(m_Externals);
  return page;
}

void CollectionDownloader::closeEvent(QCloseEvent* event)
{
  // only hidden: the downloads it asks for keep going
  event->ignore();
  hide();
}

// ---------------------------------------------------------------------------------
// browse

void CollectionDownloader::startSearch()
{
  m_SearchDelay.stop();
  m_CardModel->clear();
  m_Total   = 0;
  m_Loading = true;
  m_BrowseStatus->setText(tr("Searching..."));
  m_Client.search(domain(), m_Search->text(),
                  static_cast<NexusCollections::Sort>(m_Sort->currentData().toInt()),
                  m_Adult->isChecked(), 0, PageSize);
}

void CollectionDownloader::loadMore()
{
  if (m_Loading || m_CardModel->rowCount() >= m_Total) {
    return;
  }
  m_Loading = true;
  m_BrowseStatus->setText(tr("Loading more..."));
  m_Client.search(domain(), m_Search->text(),
                  static_cast<NexusCollections::Sort>(m_Sort->currentData().toInt()),
                  m_Adult->isChecked(), m_CardModel->rowCount(), PageSize);
}

void CollectionDownloader::onSearchDone(int offset, int total,
                                        const std::vector<CollectionSummary>& list)
{
  m_Loading = false;
  if (offset != m_CardModel->rowCount()) {
    return;  // an answer for a list that changed since
  }
  m_Total = total;
  m_CardModel->append(list);

  if (total == 0) {
    m_BrowseStatus->setText(tr("No collection found for %1.").arg(gameName()));
  } else {
    m_BrowseStatus->setText(
        tr("%1 of %2 collections").arg(m_CardModel->rowCount()).arg(total));
  }

  // a window taller than the first page asks for the next one at once; a hidden list
  // has no layout yet and would ask for every page
  QTimer::singleShot(0, this, [this] {
    if (m_Cards->isVisible() && m_Cards->verticalScrollBar()->maximum() <= CardHeight) {
      loadMore();
    }
  });
}

// ---------------------------------------------------------------------------------
// detail

void CollectionDownloader::openFile(const QString& path)
{
  QString error;
  const auto revision = readCollectionFile(path, error);
  if (!revision) {
    QMessageBox::warning(this, windowTitle(),
                         tr("%1 cannot be opened as a collection.\n\n%2")
                             .arg(QDir::toNativeSeparators(path), error));
    return;
  }
  clearRevision();
  // the answer of a collection asked for before is not shown over it
  m_Client.forgetRevision();
  onRevisionDone(*revision);
}

void CollectionDownloader::openCollection(const QString& slug, int revision)
{
  clearRevision();
  m_Revision.collection.slug = slug;
  updateAccount();

  m_Client.fetchRevision(domain(), slug, revision, true);

  show();
  raise();
  activateWindow();
}

void CollectionDownloader::clearRevision()
{
  if (m_Running) {
    toggleDownload();
  }
  if (m_Installing) {
    m_StopInstall = true;
  }

  ++m_Generation;
  m_InstallSkipped.clear();

  m_Revision = {};
  m_FileModel->reset({});
  m_Externals->clear();
  m_AskedAt.clear();
  m_Queue.clear();
  m_BrowserRow = -1;
  m_LastBytes  = -1;
  m_Speed      = 0;

  m_Name->setText(tr("Loading..."));
  m_Byline->clear();
  m_Summary->clear();
  m_Picture->clear();
  m_Totals->clear();
  m_Overall->setValue(0);
  m_ExternalsTitle->hide();
  m_Externals->hide();
  m_Pages->setCurrentIndex(1);
}

void CollectionDownloader::onRevisionDone(const CollectionRevision& revision)
{
  ++m_Generation;
  m_InstallSkipped.clear();
  m_Revision = revision;

  std::vector<CollectionFileModel::Row> rows;
  rows.reserve(revision.files.size());
  for (const auto& f : revision.files) {
    CollectionFileModel::Row row;
    row.file     = f;
    row.selected = !f.optional || m_Optional->isChecked();
    rows.push_back(std::move(row));
  }
  m_FileModel->reset(std::move(rows));

  m_Externals->clear();
  for (int i = 0; i < static_cast<int>(revision.externals.size()); ++i) {
    const auto& e = revision.externals[i];
    auto* item    = new QListWidgetItem(
        QString("%1  (%2%3)")
            .arg(e.name, e.type, e.optional ? tr(", optional") : QString()));
    item->setToolTip(Qt::convertFromPlainText(e.url));
    item->setData(Qt::UserRole, i);
    m_Externals->addItem(item);
  }
  m_ExternalsTitle->setVisible(!revision.externals.empty());
  m_Externals->setVisible(!revision.externals.empty());

  showRevision();
  m_InstalledScan = -1;
  poll();
  m_Poll.start();
}

void CollectionDownloader::showRevision()
{
  const CollectionSummary& c = m_Revision.collection;
  m_Name->setText(c.name);

  QStringList by;
  if (!c.author.isEmpty()) {
    by << tr("by %1").arg(c.author);
  }
  if (!c.category.isEmpty()) {
    by << c.category;
  }
  const bool isLocal = c.slug.isEmpty();
  if (!isLocal) {
    by << tr("revision %1").arg(c.revision);
  }
  if (c.updated.isValid()) {
    by << tr("updated %1")
              .arg(QLocale().toString(c.updated.toLocalTime().date(),
                                      QLocale::ShortFormat));
  }
  by << tr("%1 files").arg(m_Revision.files.size());
  by << localizedByteSize(c.totalSize);
  if (!isLocal) {
    by << tr("%1 endorsements").arg(compactNumber(c.endorsements));
  }
  m_Byline->setText(by.join("  \u00b7  "));

  QString text = c.summary;
  if (!m_Revision.installationInfo.trimmed().isEmpty()) {
    text += "\n\n" + tr("Instructions from the author:") + "\n" +
            m_Revision.installationInfo.trimmed();
  }
  m_Summary->setPlainText(text);
  updatePicture();
}

void CollectionDownloader::updatePicture()
{
  const QPixmap picture = m_Client.image(m_Revision.collection.imageUrl);
  if (picture.isNull()) {
    m_Picture->setText(tr("No picture"));
    return;
  }
  m_Picture->setPixmap(
      picture.scaled(m_Picture->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

bool CollectionDownloader::loggedIn() const
{
  return NexusInterface::instance().getAPIUserAccount().isValid();
}

bool CollectionDownloader::premium() const
{
  return NexusInterface::instance().getAPIUserAccount().type() ==
         APIUserAccountTypes::Premium;
}

void CollectionDownloader::updateAccount()
{
  if (!loggedIn()) {
    m_Account->setText(tr("Connect MO2 to Nexus (Settings, Nexus tab) to download "
                          "the files of a collection."));
  } else if (premium()) {
    m_Account->setText(tr("Premium account: the files download on their own, %1 at a "
                          "time.")
                           .arg(MaxInFlight));
  } else {
    m_Account->setText(
        tr("Free account: Nexus wants a click for each file. MO2 opens the page of "
           "each file in your browser: click \"Mod Manager Download\" there and the "
           "next page opens once the download starts."));
  }

  m_Download->setEnabled(loggedIn() || m_Running);
  m_Download->setText(m_Running ? tr("Stop") : tr("Download all"));
  m_OpenNext->setVisible(m_Running && !premium());
  m_Skip->setVisible(m_Running && !premium());
  m_Install->setText(m_Installing ? tr("Stop installing") : tr("Install downloaded"));
}

// ---------------------------------------------------------------------------------
// status

void CollectionDownloader::poll()
{
  using Status = CollectionFileModel::Status;

  auto& rows = m_FileModel->rows();
  if (rows.empty()) {
    return;
  }

  // nothing to show and nothing to do
  if (!isVisible() && !m_Running && !m_Installing && !m_AutoInstall->isChecked()) {
    return;
  }

  DownloadManager* dm = m_Core.downloadManager();
  const qint64 now    = m_Clock.elapsed();

  // the downloads MO2 knows, by Nexus file and by archive name
  std::map<std::pair<int, int>, int> byFile;
  QHash<QString, int> byName;
  const int count = dm->numTotalDownloads();
  for (int i = 0; i < count; ++i) {
    const ModRepositoryFileInfo* info = dm->getFileInfo(i);
    if (info != nullptr && info->modID > 0 && info->fileID > 0) {
      // a file can be there twice: one that stopped does not hide a good one
      const auto stopped = [dm](int download) {
        const auto state = dm->getState(download);
        return state == DownloadManager::STATE_CANCELED ||
               state == DownloadManager::STATE_ERROR;
      };
      const auto [it, added] = byFile.try_emplace({info->modID, info->fileID}, i);
      if (!added && (stopped(it->second) || !stopped(i))) {
        it->second = i;
      }
    }
    byName.insert(dm->getFileName(i).toLower(), i);
  }

  std::set<std::pair<int, int>> pending;
  for (int i = 0; i < dm->numPendingDownloads(); ++i) {
    const auto entry = dm->getPendingDownload(i);
    pending.insert({entry.modID, entry.fileID});
  }

  if (!m_Installing && (m_InstalledScan < 0 || now - m_InstalledScan > ScanPeriod)) {
    m_InstalledScan = now;
    m_InstalledFiles.clear();
    const unsigned int mods = ModInfo::getNumMods();
    for (unsigned int i = 0; i < mods; ++i) {
      const auto files = ModInfo::getByIndex(i)->installedFiles();
      m_InstalledFiles.insert(files.begin(), files.end());
    }
  }

  // what is shown now, to repaint only the rows that change
  std::vector<std::tuple<Status, int, QString>> shown;
  shown.reserve(rows.size());
  for (const auto& row : rows) {
    shown.emplace_back(row.status, row.percent, row.detail);
  }

  std::vector<bool> queued(rows.size(), false);
  for (int r : m_Queue) {
    queued[r] = true;
  }

  for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
    auto& row = rows[r];
    if (row.status == Status::Installing) {
      continue;
    }

    const std::pair<int, int> key{row.file.modId, row.file.fileId};
    row.download = -1;
    row.percent  = 0;
    row.detail.clear();

    auto found = byFile.find(key);
    if (found != byFile.end()) {
      row.download = found->second;
    } else if (row.file.uri.contains('.')) {
      row.download = byName.value(row.file.uri.toLower(), -1);
    }

    if (m_InstalledFiles.count(key) != 0) {
      row.status = Status::Installed;
    } else if (row.download >= 0) {
      switch (dm->getState(row.download)) {
      case DownloadManager::STATE_STARTED:
      case DownloadManager::STATE_DOWNLOADING: {
        const auto progress = dm->getProgress(row.download);
        row.status          = Status::Downloading;
        row.percent         = progress.first;
        row.detail          = progress.second;
        break;
      }
      case DownloadManager::STATE_CANCELING:
      case DownloadManager::STATE_PAUSING:
      case DownloadManager::STATE_PAUSED:
        row.status  = Status::Paused;
        row.percent = dm->getProgress(row.download).first;
        break;
      case DownloadManager::STATE_CANCELED:
      case DownloadManager::STATE_ERROR:
        row.status = Status::Failed;
        row.detail = tr("the download stopped, resume it in the Downloads tab");
        break;
      case DownloadManager::STATE_INSTALLED:
        row.status = Status::Installed;
        break;
      default:
        row.status = Status::Downloaded;
        break;
      }
    } else if (pending.count(key) != 0) {
      row.status = Status::Requesting;
    } else if (!row.selected) {
      row.status = Status::Skipped;
    } else if (r == m_BrowserRow) {
      row.status = Status::Browser;
    } else if (queued[r]) {
      row.status = Status::Queued;
    } else if (m_AskedAt.contains(r)) {
      // asked, but neither waiting nor downloading: Nexus refused it
      row.status = Status::Failed;
      row.detail = tr("Nexus refused the download");
    } else {
      row.status = Status::Missing;
    }
  }

  if (m_Running) {
    advanceQueue();
  }

  for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
    if (shown[r] != std::tie(rows[r].status, rows[r].percent, rows[r].detail)) {
      m_FileModel->rowChanged(r);
    }
  }
  updateTotals();

  if (m_AutoInstall->isChecked() && !m_Installing) {
    for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
      // an install canceled by the user is not started again on its own
      if (rows[r].selected && rows[r].status == Status::Downloaded &&
          rows[r].download >= 0 && m_InstallSkipped.count(r) == 0) {
        QTimer::singleShot(0, this, [this] {
          startInstalls();
        });
        break;
      }
    }
  }
}

void CollectionDownloader::updateTotals()
{
  using Status = CollectionFileModel::Status;

  int files = 0, done = 0, installed = 0, failed = 0, active = 0;
  qint64 bytes = 0, doneBytes = 0;
  for (const auto& row : m_FileModel->rows()) {
    if (!row.selected) {
      continue;
    }
    ++files;
    bytes += row.file.size;
    if (isDone(row.status)) {
      ++done;
      doneBytes += row.file.size;
    } else if (row.status == Status::Downloading || row.status == Status::Paused) {
      doneBytes += row.file.size * row.percent / 100;
    }
    if (row.status == Status::Installed) {
      ++installed;
    } else if (row.status == Status::Failed) {
      ++failed;
    }
    if (row.status == Status::Downloading || row.status == Status::Requesting) {
      ++active;
    }
  }

  const qint64 now = m_Clock.elapsed();
  if (m_LastBytes >= 0 && now > m_LastTime) {
    const double instant =
        std::max<qint64>(0, doneBytes - m_LastBytes) * 1000.0 / (now - m_LastTime);
    m_Speed = active == 0 ? 0 : m_Speed * 0.8 + instant * 0.2;
  }
  m_LastBytes = doneBytes;
  m_LastTime  = now;

  m_Overall->setValue(bytes > 0 ? static_cast<int>(doneBytes * 1000 / bytes) : 0);

  QStringList parts;
  parts << tr("%1 of %2 files").arg(done).arg(files);
  parts << tr("%1 of %2").arg(localizedByteSize(doneBytes), localizedByteSize(bytes));
  if (m_Speed > 1024 && active > 0) {
    parts << tr("%1/s").arg(localizedByteSize(static_cast<qint64>(m_Speed)));
    parts << tr("%1 left").arg(
        duration(static_cast<qint64>((bytes - doneBytes) / m_Speed)));
  }
  parts << tr("%1 installed").arg(installed);
  if (failed > 0) {
    parts << tr("%1 failed").arg(failed);
  }
  m_Totals->setText(parts.join("  \u00b7  "));
}

// ---------------------------------------------------------------------------------
// downloads

void CollectionDownloader::toggleDownload()
{
  if (m_Running) {
    m_Running = false;
    m_Queue.clear();
    if (m_BrowserRow >= 0) {
      m_AskedAt.remove(m_BrowserRow);
    }
    m_BrowserRow = -1;
    updateAccount();
    poll();
    return;
  }

  if (!loggedIn()) {
    updateAccount();
    return;
  }

  fillQueue();
  if (m_Queue.empty()) {
    m_Totals->setText(tr("Every selected file is downloaded already."));
    return;
  }

  m_Running = true;
  updateAccount();
  poll();
}

void CollectionDownloader::fillQueue()
{
  m_Queue.clear();
  const auto& rows = m_FileModel->rows();
  for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
    const auto status = rows[r].status;
    if (rows[r].selected && (status == CollectionFileModel::Status::Missing ||
                             status == CollectionFileModel::Status::Failed)) {
      // a failed one is asked again
      if (rows[r].download < 0) {
        m_AskedAt.remove(r);
        m_Queue.push_back(r);
      }
    }
  }
}

void CollectionDownloader::advanceQueue()
{
  using Status = CollectionFileModel::Status;
  auto& rows   = m_FileModel->rows();

  if (premium()) {
    int inFlight = 0;
    for (const auto& row : rows) {
      if (row.status == Status::Requesting || row.status == Status::Downloading) {
        ++inFlight;
      }
    }

    while (inFlight < MaxInFlight && !m_Queue.empty()) {
      const int r = m_Queue.front();
      m_Queue.erase(m_Queue.begin());
      auto& row = rows[r];
      if (!row.selected || !canAsk(row.status) || row.download >= 0) {
        continue;
      }
      m_AskedAt[r] = m_Clock.elapsed();
      row.status   = Status::Requesting;
      m_Core.downloadManager()->startDownloadNexusFile(
          m_Core.managedGame()->gameShortName(), row.file.modId, row.file.fileId);
      ++inFlight;
    }

    if (m_Queue.empty() && inFlight == 0) {
      m_Running = false;
      updateAccount();
    }
    return;
  }

  // free account: one page at a time, the next one once the file is on its way
  if (m_BrowserRow >= 0) {
    const auto status = rows[m_BrowserRow].status;
    if (status != Status::Browser && status != Status::Missing) {
      m_BrowserRow = -1;
    }
  }
  if (m_BrowserRow < 0) {
    openNextPage();
  }
}

void CollectionDownloader::openNextPage()
{
  using Status = CollectionFileModel::Status;
  auto& rows   = m_FileModel->rows();

  while (!m_Queue.empty()) {
    const int r = m_Queue.front();
    m_Queue.erase(m_Queue.begin());
    auto& row = rows[r];
    if (!row.selected || !canAsk(row.status) || row.download >= 0) {
      continue;
    }
    m_BrowserRow = r;
    m_AskedAt[r] = m_Clock.elapsed();
    row.status   = Status::Browser;
    m_FileModel->rowChanged(r);
    QDesktopServices::openUrl(
        QUrl(NexusCollections::filePageUrl(domain(), row.file.modId, row.file.fileId)));
    return;
  }

  m_BrowserRow = -1;
  m_Running    = false;
  updateAccount();
}

void CollectionDownloader::skipCurrent()
{
  if (m_BrowserRow >= 0) {
    m_AskedAt.remove(m_BrowserRow);
    m_BrowserRow = -1;
  }
  if (m_Running) {
    openNextPage();
  }
  poll();
}

// ---------------------------------------------------------------------------------
// install

void CollectionDownloader::installDownloaded()
{
  if (!m_Installing) {
    m_InstallSkipped.clear();
    startInstalls();
  }
}

void CollectionDownloader::startInstalls()
{
  if (m_Installing) {
    return;
  }
  m_Installing  = true;
  m_StopInstall = false;
  updateAccount();
  installNext();
}

void CollectionDownloader::installNext()
{
  using Status = CollectionFileModel::Status;

  // the indices of the download manager may have moved during the last install
  m_Installing    = false;
  m_InstalledScan = -1;
  poll();
  m_Installing = true;

  auto& rows = m_FileModel->rows();
  int index  = -1;
  for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
    if (rows[r].selected && rows[r].status == Status::Downloaded &&
        rows[r].download >= 0 && m_InstallSkipped.count(r) == 0) {
      index = r;
      break;
    }
  }
  const auto next = index < 0 ? rows.end() : rows.begin() + index;

  if (m_StopInstall || next == rows.end()) {
    m_Installing  = false;
    m_StopInstall = false;
    updateAccount();
    poll();
    return;
  }

  next->status = Status::Installing;
  m_FileModel->rowsChanged();
  const int download = next->download;
  const int row      = static_cast<int>(next - rows.begin());

  // the installer runs the event loop: another collection can be opened meanwhile
  const int generation   = m_Generation;
  const ModInfo::Ptr mod = m_Core.installDownload(download);
  if (generation != m_Generation) {
    QTimer::singleShot(0, this, &CollectionDownloader::installNext);
    return;
  }

  if (!mod) {
    // canceled or failed: not asked again in this pass
    log::debug("collections: install of '{}' did not finish",
               m_FileModel->rows()[row].file.fileName);
    m_InstallSkipped.insert(row);
  }
  m_FileModel->rows()[row].status = Status::Missing;
  m_FileModel->rowChanged(row);

  QTimer::singleShot(0, this, &CollectionDownloader::installNext);
}
