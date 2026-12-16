#pragma once

#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QVariant>

#include <stdexcept>

namespace ai::ui::test_support {

// Test-owned failure endpoint for metadata/legacy-run fixtures. It never uses
// Ollama's port or an external server; every attempted request gets a fixed 404.
// Declare it before the BackendBridge so it outlives the bridge's workers.
class RefusingLoopbackServer final {
public:
    RefusingLoopbackServer()
    {
        QObject::connect(&server_, &QTcpServer::newConnection, &server_, [this] {
            while (server_.hasPendingConnections()) {
                QTcpSocket* socket = server_.nextPendingConnection();
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] {
                    socket->readAll();
                    if (socket->property("replied").toBool()) return;
                    socket->setProperty("replied", true);
                    socket->write("HTTP/1.1 404 Fixture refusal\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        if (!server_.listen(QHostAddress::LocalHost, 0)) {
            throw std::runtime_error("Cannot listen on the test-owned loopback endpoint");
        }
    }

    [[nodiscard]] QString baseUrl() const
    {
        return QStringLiteral("http://127.0.0.1:%1/v1").arg(server_.serverPort());
    }

private:
    QTcpServer server_;
};

} // namespace ai::ui::test_support
