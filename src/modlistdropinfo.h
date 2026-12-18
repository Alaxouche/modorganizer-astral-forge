#ifndef MODLISTDROPINFO_H
#define MODLISTDROPINFO_H

#include <optional>
#include <vector>

#include <QMimeData>
#include <QString>
#include <QUrl>

class OrganizerCore;

// small class that extract information from mimeData
//
class ModListDropInfo
{
public:
  // text value for the mime-data for the various possible
  // origin (not for external drops)
  //
  static constexpr const char* ModText      = "mod";
  static constexpr const char* DownloadText = "download";

  // the mods or downloads of a drag, by path, so that another Mod Organizer window
  // (another process) can use them: the rows of the standard item data are only
  // meaningful in the list they come from
  static constexpr const char* ItemsMime = "application/x-mo2-items";

  struct Item
  {
    QString path;  // mod folder or archive
    QString name;  // mod name or archive file name
    bool enabled = false;
  };

  // adds the items of a drag started in this process
  static void addItems(QMimeData* mimeData, bool mods, const std::vector<Item>& items);

  // the items of a drag started in another process; false if there are none
  static bool foreignItems(const QMimeData* mimeData, bool& mods,
                           std::vector<Item>& items);

public:
  struct RelativeUrl
  {
    const QUrl url;
    const QString relativePath;
    const QString originName;
  };

public:
  ModListDropInfo(const QMimeData* mimeData, OrganizerCore& core);

  // returns true if this drop is valid
  //
  bool isValid() const;

  // returns true if these data corresponds to drag&drop
  // of local files (e.g. from overwrite)
  //
  bool isLocalFileDrop() const;

  // returns true if these data corresponds to drag&drop
  // of mod in the list
  //
  bool isModDrop() const;

  // returns true if these data corresponds to drag&drop
  // from the download list
  //
  bool isDownloadDrop() const;

  // returns true if these data corresponds to dropping
  // an archive for installation
  //
  bool isExternalArchiveDrop() const;

  // returns true if these data corresponds to dropping
  // a folder for copy
  //
  bool isExternalFolderDrop() const;

  // returns true if these data are mods or downloads dragged from another
  // Mod Organizer window
  //
  bool isForeignDrop() const { return m_foreign; }

  const auto& rows() const { return m_rows; }
  const auto& download() const { return m_download; }
  const auto& localUrls() const { return m_localUrls; }
  const auto& externalUrl() const { return m_url; }

private:
  friend class ModList;

  // retrieve the relative path of file and its origin given a URL from Mime data
  // returns an empty optional if the URL is not a valid file for dropping
  //
  std::optional<RelativeUrl> relativeUrl(const QUrl&) const;

private:
  // rows for drag&drop between views
  std::vector<int> m_rows;
  int m_download;  // -1 if invalid

  // local URLs from the data (relative path + origin name)
  std::vector<RelativeUrl> m_localUrls;

  // external URL
  QUrl m_url;

  // items from another process
  bool m_foreign = false;
};

#endif
