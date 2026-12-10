#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>

/**
 * L1-6c (design sections 76.3 and 81): the STATELESS address hint of the provider form.
 *
 * `inspect(...)` is a deterministic read of the values it is given: it composes the existing pure Application functions
 * (usesConfigurableEndpoint, credentialRequirement, parseProviderEndpoint, parseEndpointSyntax, AddressProblem) and nothing else. It has no
 * dependency (no catalog, no service, no store, no runtime, no browser, no worker), keeps no state and no cache between calls, emits no
 * signal, starts no timer, never calls processEvents, writes no field, never logs its input and never reads a secret or the network.
 *
 * It is a HINT, not the decision of save. The decision stays with ProviderCatalogController -> ProviderCatalogService: only they read the
 * CURRENT record and keep or rewrite the stored bytes. The hint describes the snapshot the caller passes (`storedKind` / `storedBaseUrl`
 * are the VISIBLE values of openForEdit, not the bytes); it does not predict a name error, a storage or gate error, a missing record or
 * an edit of the record after the form was opened. `text` is exactly what the caller is going to save: the advisor imitates no form trim.
 *
 * The map has EXACTLY these 12 keys, always all present, rebuilt whole on every call (strings are QString, flags are bool):
 *   status           not_applicable | unknown_kind | unchanged | empty | invalid | policy_refused | valid
 *   code             "" | provider.unknown_kind | provider.address_invalid | provider.address_policy_refused
 *   problem          addressProblemToken of the syntax problem (only status invalid), otherwise ""
 *   addressClass     loopback | private_network | other | "" (only from a successful syntax parse; never for cloud / unknown kinds)
 *   canonical        the canonical address, ONLY for status valid (otherwise "")
 *   canonicalDiffers canonical != text (only status valid)
 *   pathEmpty        an accepted parse carries the path-empty note (usually "/v1" is expected)
 *   legacyInvalid    only status unchanged: the visible stored address would not be accepted today (a warning, never a veto)
 *   requirement      required | optional | unknown (by kind only)
 *   saveAllowed      the ADDRESS part of the decision (not_applicable / unchanged / valid -> true)
 *   hintId, text     closed table of fixed sentences: no input, no kind, no secret, no diagnostic text of the Application layer
 *
 * Thread: created, used and destroyed on one thread (the UI thread); the methods read only their arguments and constants.
 */
class ProviderAddressAdvisor final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString ollamaPreset READ ollamaPreset CONSTANT)

public:
    explicit ProviderAddressAdvisor(QObject* parent = nullptr);
    ~ProviderAddressAdvisor() override;

    /// "http://localhost:11434/v1": the ONE definition of the Ollama address. Not probed, not checked, no model is loaded.
    [[nodiscard]] QString ollamaPreset() const;

    /// The closed 12-key map above. `unchanged` := editMode && kind == storedKind && text == storedBaseUrl (visible QString, length-aware).
    Q_INVOKABLE QVariantMap inspect(
        const QString& kind, const QString& text, const QString& storedKind, const QString& storedBaseUrl, bool editMode) const;
};
