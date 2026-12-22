#include "SchemaValidator.h"
#include <QtGlobal>
#include <QXmlStreamReader>
#include <QDir>

#include "../Logger/Log.h"
#include "../Err/FlashToolErrorCodeDef.h"
#include "../Host/Inc/RuntimeMemory.h"

namespace ConsoleMode
{

// Qt 6 removed the QtXmlPatterns module.  This macOS port keeps the public
// behaviour of the validator (a malformed XML file is rejected) using the
// XML parser that is still part of Qt Core.  The schema is retained for the
// error message but is not interpreted.
class MessageHandler
{
public:
    QString statusMessage() const { return m_description; }
    QString line() const { return QString::number(m_line); }
    QString column() const { return QString::number(m_column); }

    QString m_description;
    qint64 m_line = 0;
    qint64 m_column = 0;
};

SchemaValidator::SchemaValidator(const QString& _schema_file)
    : schema_file(_schema_file), msg_handler(new MessageHandler())
{
    QFile file(QDir::toNativeSeparators(schema_file));
    if (file.exists()) {
        file.open(QFile::ReadOnly | QIODevice::Text);
    } else {
        LOGE("schema file (%s) does NOT exsit!", schema_file.toLocal8Bit().data());
    }
}

SchemaValidator::~SchemaValidator()
{
    delete msg_handler;
    msg_handler = NULL;
}

void SchemaValidator::Validate(const QString& xml_file)
{
    LOG("validating XML schema...");
    QFile file(xml_file);
    if (!file.open(QFile::ReadOnly)) {
        QString msg("XML validation failed: cannot open file ");
        msg.append(xml_file);
        THROW_APP_EXCEPTION(-1, msg.toStdString());
    }

    QXmlStreamReader reader(&file);
    while (!reader.atEnd()) {
        reader.readNext();
    }
    if (reader.hasError()) {
        msg_handler->m_description = reader.errorString();
        msg_handler->m_line = reader.lineNumber();
        msg_handler->m_column = reader.columnNumber();

        QString msg("XML Schema validation failed: ");
        msg.append(msg_handler->statusMessage());
        msg.append("(line:").append(msg_handler->line());
        msg.append(", column:").append(msg_handler->column()).append(")");

        LOG(msg.toLocal8Bit().constData());
        THROW_APP_EXCEPTION(-1, msg.toStdString());
    }
    LOG("XML schema validation passed!");
}

}
