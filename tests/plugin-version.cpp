/* SPDX-License-Identifier: GPL-2.0-or-later */
// The built provider must carry the version from the VERSION file.
//
// moc looks for the metadata file named in Q_PLUGIN_METADATA next to the header
// first, and only then in the include path. A thunderbirdcalendarplugin.json in
// src/ would therefore silently replace the one generated from the template.
// That goes unnoticed while the two versions agree, so its absence is checked
// as well as the embedded version.
//
// Usage: plugin-version <plugin> <expected version> <source directory>

#include <QCoreApplication>
#include <QFile>
#include <QJsonObject>
#include <QPluginLoader>
#include <QString>

#include <cstdlib>
#include <iostream>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList arguments = app.arguments();
    if (arguments.size() != 4) {
        std::cerr << "Usage: " << argv[0] << " <plugin> <expected version> <source directory>\n";
        return 2;
    }

    const QString shadowing = arguments.at(3) + QStringLiteral("/thunderbirdcalendarplugin.json");
    if (QFile::exists(shadowing)) {
        std::cerr << shadowing.toStdString() << " would take precedence over the generated metadata; delete it\n";
        return EXIT_FAILURE;
    }

    // Reads the metadata without loading the plugin.
    const QPluginLoader loader(arguments.at(1));
    const QString version = loader.metaData()
                                .value(QStringLiteral("MetaData"))
                                .toObject()
                                .value(QStringLiteral("KPlugin"))
                                .toObject()
                                .value(QStringLiteral("Version"))
                                .toString();
    if (version != arguments.at(2)) {
        std::cerr << "the plugin carries version '" << version.toStdString() << "', expected '"
                  << arguments.at(2).toStdString() << "'\n";
        return EXIT_FAILURE;
    }
    std::cout << "Plugin version test passed: " << version.toStdString() << '\n';
    return EXIT_SUCCESS;
}
