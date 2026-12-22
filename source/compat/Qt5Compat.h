#ifndef SPFT_QT5COMPAT_H
#define SPFT_QT5COMPAT_H

// Small compatibility layer for APIs that were removed between Qt 5 and Qt 6.
// QRegExpValidator lived in QtGui in Qt 5 and is not shipped by Qt5Compat.
#include <QValidator>
#include <QRegExp>
#include <QRegularExpression>

class QRegExpValidator : public QValidator
{
public:
    explicit QRegExpValidator(QObject *parent = nullptr)
        : QValidator(parent) {}
    QRegExpValidator(const QRegExp &rx, QObject *parent = nullptr)
        : QValidator(parent), rx_(rx) {}

    void setRegExp(const QRegExp &rx) { rx_ = rx; }
    const QRegExp &regExp() const { return rx_; }

    State validate(QString &input, int &) const override
    {
        if (rx_.isEmpty())
            return Acceptable;
        QRegularExpression re(QString("^(?:%1)$").arg(rx_.pattern()));
        QRegularExpressionMatch m = re.match(input, 0, QRegularExpression::PartialPreferCompleteMatch);
        if (m.hasMatch() && m.capturedLength() == input.size())
            return Acceptable;
        if (m.hasPartialMatch())
            return Intermediate;
        return Invalid;
    }

private:
    QRegExp rx_;
};

#endif
