#ifndef MODORGANIZER_POINTLESSFILES_INCLUDED
#define MODORGANIZER_POINTLESSFILES_INCLUDED

// Files a mod ships that the game never reads: readmes, licenses, changelogs,
// documentation folders. They are left out when a mod is installed and are not
// counted as conflicts, both optional (Settings > General).
//
// A pattern is a wildcard, case insensitive, with {a,b} alternatives:
//   "name"   a file name, in any folder of the mod
//   "/name"  a file at the root of the mod only
//   "name/"  a folder at the root of the mod, with everything in it

#include <QDateTime>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <memory>

namespace MOBase
{
class IFileTree;
}

namespace pointlessfiles
{

QStringList defaultPatterns();

class Matcher
{
public:
  Matcher() = default;
  explicit Matcher(const QStringList& patterns);

  bool empty() const;

  // path relative to the root of the mod, either separator
  bool matchesFile(QStringView relativePath) const;

  // name of a folder at the root of the mod
  bool matchesRootFolder(QStringView name) const;

private:
  QRegularExpression m_anyFile;
  QRegularExpression m_rootFile;
  QRegularExpression m_rootFolder;
};

// the matcher for the current settings; built again when the patterns change
const Matcher& current(const QStringList& patterns);

// removes the matching files and folders from an installation tree, and the folders
// they leave empty; nothing is removed when it would leave the tree without a file.
// Returns the paths removed.
QStringList prune(const std::shared_ptr<MOBase::IFileTree>& tree, const Matcher& m);

// the same on a folder on the disk, for installers that extract the files themselves
// and for the mods already installed: the matching files and root folders of the
// folder, relative to it, folders ending with '/'. meta.ini is never one of them, and
// nothing is found in a folder made of such files only.
QStringList findInFolder(const QString& folder, const Matcher& m);

// removes the folders of the given paths, relative to the folder, that are left empty
void removeEmptyFolders(const QString& folder, const QStringList& removed);

// deletes what findInFolder() finds and was created since the given time, and the
// folders it leaves empty: what an installation added, not what the mod it was merged
// into had. Returns the paths removed, relative to the folder.
QStringList pruneFolder(const QString& folder, const Matcher& m,
                        const QDateTime& since);

}  // namespace pointlessfiles

#endif  // MODORGANIZER_POINTLESSFILES_INCLUDED
