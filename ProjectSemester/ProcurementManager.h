#pragma once

#include <vector>
#include <memory>
#include <string>
#include <map>

#include "ProcurementOrder.h"
#include "MaterialManager.h"
#include "InventoryManager.h"
#include "MovementLogger.h"

using namespace std;


// ================================================================
// PROCUREMENT MANAGER
// ================================================================
// Owns every Procurement Order and its own persistence file
// (kept separate from warehouse_data.xlsx - see save()/load()).
// Every mutating call (create/confirm/receive) saves immediately,
// the same way MovementLogger writes on every movement, so no
// Procurement data depends on the manual Save Data button.

class ProcurementManager
{
private:

    vector<unique_ptr<ProcurementOrder>> orders;

    string filename;

    int nextNumber;

    // One Order Confirmation PDF, and any number of Lieferschein
    // (delivery note) PDFs, per "PRC-######" - shared across every
    // material line of that order, since that is how the supplier's
    // own documents cover it. Several Lieferscheine are expected
    // (one per shipment, for a partial delivery), so those are a
    // list rather than a single path; a new upload always adds
    // another one, never replaces. Stored as absolute file paths
    // under the user's configured Documents Folder (see DataManager::
    // getDocumentsFolder()). Persisted separately from the order
    // lines themselves (own file) so their fragile packed line format
    // never has to change.

    map<string, string> orderConfirmationPaths;
    map<string, vector<string>> lieferscheinPaths;

    string documentsFilename;

    bool saveDocuments();
    bool loadDocuments();

    MaterialManager* materialManager;
    InventoryManager* inventoryManager;
    MovementLogger* movementLogger;

    // Generates the next consecutive ID, e.g. "PRC-000001"
    string generateNextID();

    // "Source: PRJ-000006 | Material: 008-200023 (Name) | Supplier: X |
    // WH: 1" - the part every movement-history line about one
    // order line shares (Source is "Manual" for an order that was not
    // registered from a Projection). See data/movement_ledger.csv.
    string describeLineForHistory(
        const ProcurementOrder& order) const;

public:

    // Constructor
    ProcurementManager(
        MaterialManager* matManager = nullptr,
        InventoryManager* invManager = nullptr,
        MovementLogger* logger = nullptr,
        string file = "data/procurement_orders.txt");

    void setMaterialManager(
        MaterialManager* manager);

    void setInventoryManager(
        InventoryManager* manager);

    void setMovementLogger(
        MovementLogger* logger);

    // Reserves and returns a fresh "PRC-######" ID without creating
    // any order line yet. Used to register several materials under
    // one shared Procurement Order number (one action = one PRC),
    // by passing the same reserved ID as explicitID to createOrder
    // for each material/line.
    string reserveNextID();

    // Create a new Procurement Order line (status starts as
    // "Ordered"). projectionID is internal-only: which Projection
    // batch (if any) this order was registered from - see
    // ProcurementOrder. When explicitID is non-empty, it is used as
    // the order's ID instead of generating a new one - this is how
    // several materials registered in one action end up sharing the
    // same "PRC-######" number as separate lines.
    ProcurementOrder* createOrder(
        const string& productID,
        const string& materialID,
        int warehouseID,
        const string& orderDate,
        double orderedQuantity,
        const string& comment,
        const string& projectionID = "",
        const string& explicitID = "",
        const string& supplierName = "");

    // Supplier an order line was placed with: the stored one, or (older
    // orders) the Material's current primary Supplier. "" if none.
    string orderSupplierName(
        const ProcurementOrder& order) const;

    // That Supplier's own part number for the Material ("" if none).
    string orderSupplierPartNumber(
        const ProcurementOrder& order) const;

    // True if the Material can be bought from that Supplier (primary or
    // one of its additional Suppliers).
    bool materialHasSupplier(
        const string& materialID,
        const string& supplierName) const;

    // Changes the Supplier of every line of one PRC. Returns an error
    // text, or "" on success.
    string setOrderSupplier(
        const string& id,
        const string& supplierName);

    // Search - a "PRC-######" ID may be shared by several lines
    // (one per material), so lookups always disambiguate by
    // materialID for a specific line. findOrder(id) alone just
    // checks whether any line with that ID exists at all.
    ProcurementOrder* findOrder(
        const string& id);

    ProcurementOrder* findOrder(
        const string& id,
        const string& materialID);

    // All lines sharing one "PRC-######" ID (one Procurement Order
    // covering several materials).
    vector<ProcurementOrder*> findOrderLines(
        const string& id);

    // Confirmation (one specific material line within an order)
    bool confirmOrder(
        const string& id,
        const string& materialID,
        const string& confirmationDate,
        double confirmedQuantity);

    // Changes the confirmed quantity of an already confirmed line
    // (e.g. the supplier delivers more than confirmed). Never below
    // what was already received. On failure, error says why.
    // apply = false only checks (no change), so a whole batch can be
    // validated before anything is saved.
    bool changeConfirmedQuantity(
        const string& id,
        const string& materialID,
        double newQuantity,
        string& error,
        bool apply = true);

    // Admin correction of a receipt booked by mistake (e.g. saved
    // twice): the receipt is reduced to newQuantity (0 = removed) and
    // the difference leaves the Warehouse with a "RECEIPT CORRECTION"
    // movement. Only ever reduces; fails if the stock was already
    // used. removeAllowed: false when removing would shift the index
    // of a receipt that is already on an invoice.
    bool correctReceipt(
        const string& id,
        const string& materialID,
        int receiptIndex,
        double newQuantity,
        bool removeAllowed,
        string& error,
        bool apply = true);

    // Adds a (possibly partial) receipt and performs the matching
    // Goods Receipt into the order's Warehouse (one specific
    // material line within an order).
    bool receiveOrder(
        const string& id,
        const string& materialID,
        const string& receiptDate,
        double receivedQuantity,
        const string& comment);

    // Deletes one material line outright (used when the confirmed
    // quantity is set to 0, meaning that line was never actually
    // needed). Refuses to delete a line that already has receipts
    // recorded against it - those already exist in inventory/
    // movement history and must not silently disappear from
    // Procurement.
    bool deleteOrder(
        const string& id,
        const string& materialID);

    // Closes every material line of this order that is still pending
    // (the rest was already received) - the supplier is not going to
    // deliver the remainder, so those units stop counting as pending
    // and the order moves out of Confirmed Orders into Archived
    // Orders, marked "Closed (Incomplete)" rather than "Completed".
    // Whatever was already received stays in inventory untouched.
    // Returns false if there was nothing pending left to close.
    bool closeOrder(
        const string& id);

    // Admin: reactivates a closed ("Closed (Incomplete)") or cancelled
    // order. Every closed line counts as pending again for what the
    // supplier never delivered (back to Confirmed Orders); a cancelled
    // line becomes an open order again (Open Orders).
    // Returns false if the order has no closed or cancelled line.
    bool reopenOrder(
        const string& id);

    // Cancels every material line of this order that has not yet been
    // confirmed by the supplier (still status "Ordered"). Used from
    // Open Orders when an order will never be confirmed. Moves the
    // order to Archived Orders marked "Cancelled" instead of deleting
    // it outright, so the consecutive PRC numbering never has a gap
    // that looks like missing/lost data. Returns false if there was
    // nothing left to cancel (e.g. every line is already confirmed).
    bool cancelOrder(
        const string& id);

    // Sets (or, with an empty date, clears) the optional estimated
    // receipt date of a whole Procurement Order: one date per
    // "PRC-######", stored on each of its lines that is still
    // waiting for goods (Completed, Closed or Cancelled lines keep
    // theirs untouched). Returns false if no line could be updated.
    bool setEstimatedReceiptDate(
        const string& id,
        const string& date);

    // Access
    const vector<unique_ptr<ProcurementOrder>>&
        getOrders() const;

    // Persistence
    bool save();
    bool load();

    // Clear all orders (used when reloading system data)
    void clear();

    // ------------------------------------------------------------
    // Procurement documents (Order Confirmation / Lieferschein)
    // ------------------------------------------------------------
    // Shared across every material line of a "PRC-######" - see the
    // fields above. Saves immediately, same as every other mutating
    // call here.

    // Order Confirmation: a single file - a new upload replaces the
    // previous one. Setting an empty path clears the attachment.
    bool setOrderConfirmationPath(
        const string& id,
        const string& path);

    string getOrderConfirmationPath(
        const string& id) const;

    // Lieferschein: any number of files (one per shipment/partial
    // delivery) - a new upload always adds another one.
    bool addLieferscheinPath(
        const string& id,
        const string& path);

    vector<string> getLieferscheinPaths(
        const string& id) const;

    // Takes one Lieferschein off the order (index is 0-based). The
    // file itself stays in the Documents Folder.
    bool removeLieferscheinPath(
        const string& id,
        size_t index);
};
