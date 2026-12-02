#include "ProcurementManager.h"

#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <algorithm>

using namespace std;

namespace fs = std::filesystem;


// ================================================================
// FIELD SANITIZING (free text fields must not break the format)
// ================================================================

static string sanitizeField(const string& value)
{
    string result = value;

    replace(result.begin(), result.end(), '|', ' ');
    replace(result.begin(), result.end(), '~', ' ');
    replace(result.begin(), result.end(), ',', ';');
    replace(result.begin(), result.end(), '\n', ' ');
    replace(result.begin(), result.end(), '\r', ' ');

    return result;
}


// A Supplier name is stored in its own field, so only the characters
// that would break the line format are replaced (commas are fine).
static string sanitizeSupplierField(const string& value)
{
    string result = value;

    replace(result.begin(), result.end(), '|', ' ');
    replace(result.begin(), result.end(), '\n', ' ');
    replace(result.begin(), result.end(), '\r', ' ');

    return result;
}

// Orders saved by the first version stored the Supplier name with its
// commas turned into ';'. This gives back the real name: the Supplier
// of the Material (primary or additional) whose name matches once
// the same replacement is applied. Anything else is returned as is.
static string restoreSupplierName(
    MaterialManager* materialManager,
    const string& materialID,
    const string& stored)
{
    if (stored.find(';') == string::npos ||
        materialManager == nullptr)
    {
        return stored;
    }

    Material* material = materialManager->findMaterial(materialID);

    if (material == nullptr)
    {
        return stored;
    }

    auto matches = [&](Supplier* supplier) -> bool
    {
        if (supplier == nullptr)
        {
            return false;
        }

        string name = supplier->getName();

        replace(name.begin(), name.end(), ',', ';');

        return name == stored;
    };

    if (matches(material->getSupplier()))
    {
        return material->getSupplier()->getName();
    }

    for (const auto& link : material->getAdditionalSuppliers())
    {
        if (matches(link.supplier))
        {
            return link.supplier->getName();
        }
    }

    return stored;
}


// ================================================================
// SPLIT HELPER
// ================================================================

static vector<string> splitBy(
    const string& value,
    char delimiter)
{
    vector<string> result;

    stringstream stream(value);

    string token;

    while (getline(stream, token, delimiter))
    {
        result.push_back(token);
    }

    return result;
}


// ================================================================
// FORMAT-DETECTION HELPER (for load() below)
// ================================================================
// A plain whole number (warehouseID, in the old file layout before
// materialName was added) - vs. free text (materialName, in the
// current layout). Used to tell the two file layouts apart so
// existing data files load correctly without a separate migration
// step.

static bool isAllDigits(const string& value)
{
    if (value.empty())
    {
        return false;
    }

    for (char c : value)
    {
        if (!isdigit(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }

    return true;
}


// ================================================================
// MOVEMENT HISTORY - SHARED LINE DESCRIPTION
// ================================================================

string ProcurementManager::describeLineForHistory(
    const ProcurementOrder& order) const
{
    string materialName = order.getMaterialName();

    string supplierName = orderSupplierName(order);

    if (supplierName.empty())
    {
        supplierName = "No Supplier";
    }

    if (materialManager != nullptr)
    {
        Material* material =
            materialManager->findMaterial(
                order.getMaterialID());

        if (material != nullptr)
        {
            materialName = material->getName();
        }
    }

    return
        "Source: " +
        (order.getProjectionID().empty() ?
            string("Manual") : order.getProjectionID()) +
        " | Material: " + order.getMaterialID() +
        " (" + materialName + ")" +
        " | Supplier: " + supplierName +
        " | WH: " + to_string(order.getWarehouseID());
}


// ================================================================
// CONSTRUCTOR
// ================================================================

ProcurementManager::ProcurementManager(
    MaterialManager* matManager,
    InventoryManager* invManager,
    MovementLogger* logger,
    string file)
{
    materialManager = matManager;
    inventoryManager = invManager;
    movementLogger = logger;

    filename = file;

    nextNumber = 1;

    // Create parent directory if necessary

    fs::path path(filename);

    if (!path.parent_path().empty())
    {
        fs::create_directories(
            path.parent_path());
    }

    // Documents (Order Confirmation / Lieferschein) live in their own
    // small file next to the orders file, e.g.
    // "data/procurement_documents.txt" alongside
    // "data/procurement_orders.txt".

    documentsFilename =
        (path.parent_path() / "procurement_documents.txt").string();

    load();
    loadDocuments();
}


// ================================================================
// SET MATERIAL MANAGER
// ================================================================

void ProcurementManager::setMaterialManager(
    MaterialManager* manager)
{
    materialManager = manager;
}


// ================================================================
// SET INVENTORY MANAGER
// ================================================================

void ProcurementManager::setInventoryManager(
    InventoryManager* manager)
{
    inventoryManager = manager;
}


void ProcurementManager::setMovementLogger(
    MovementLogger* logger)
{
    movementLogger = logger;
}


// ================================================================
// GENERATE NEXT ID
// ================================================================

string ProcurementManager::generateNextID()
{
    ostringstream stream;

    stream << "PRC-"
        << setfill('0')
        << setw(6)
        << nextNumber;

    nextNumber++;

    return stream.str();
}


// ================================================================
// RESERVE NEXT ID
// ================================================================

string ProcurementManager::reserveNextID()
{
    return generateNextID();
}


// ================================================================
// CREATE ORDER
// ================================================================

ProcurementOrder* ProcurementManager::createOrder(
    const string& productID,
    const string& materialID,
    int warehouseID,
    const string& orderDate,
    double orderedQuantity,
    const string& comment,
    const string& projectionID,
    const string& explicitID,
    const string& supplierName)
{
    orderedQuantity = roundQty(orderedQuantity);

    if (materialID.empty() ||
        orderedQuantity <= 0)
    {
        return nullptr;
    }

    string id =
        explicitID.empty() ?
        generateNextID() : explicitID;

    orders.push_back(
        make_unique<ProcurementOrder>(
            id,
            productID,
            materialID,
            warehouseID,
            orderDate,
            orderedQuantity,
            sanitizeField(comment)));

    orders.back()->setProjectionID(
        projectionID);

    {
        string chosenSupplier = supplierName;

        // No explicit choice: remember the primary Supplier as of now,
        // so the order keeps it if the primary is changed later.
        if (chosenSupplier.empty() &&
            materialManager != nullptr)
        {
            Material* supplied =
                materialManager->findMaterial(materialID);

            if (supplied != nullptr &&
                supplied->getSupplier() != nullptr)
            {
                chosenSupplier =
                    supplied->getSupplier()->getName();
            }
        }

        orders.back()->setSupplierName(
            sanitizeSupplierField(chosenSupplier));
    }

    // Snapshot the Material's current name into the order itself, so
    // the persisted record stays self-explanatory even if the
    // Material is later renamed or removed from the catalog.
    if (materialManager != nullptr)
    {
        Material* material =
            materialManager->findMaterial(materialID);

        if (material != nullptr)
        {
            orders.back()->setMaterialName(
                material->getName());
        }
    }

    save();

    // Procurement milestones always go into the movement history
    // (unlike Save/Load events, they do not depend on the "Log data
    // operations" setting) - see data/movement_ledger.csv.

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT ORDER CREATED",
            "ID: " + id +
            " | " + describeLineForHistory(*orders.back()) +
            " | Product: " +
            (productID.empty() ? string("-") : productID) +
            " | Qty: " + formatQty(orderedQuantity) +
            " | Order Date: " + orderDate);
    }

    return orders.back().get();
}


// ================================================================
// SUPPLIER OF AN ORDER LINE
// ================================================================

string ProcurementManager::orderSupplierName(
    const ProcurementOrder& order) const
{
    if (!order.getSupplierName().empty())
    {
        return restoreSupplierName(
            materialManager,
            order.getMaterialID(),
            order.getSupplierName());
    }

    if (materialManager != nullptr)
    {
        Material* material =
            materialManager->findMaterial(
                order.getMaterialID());

        if (material != nullptr &&
            material->getSupplier() != nullptr)
        {
            return material->getSupplier()->getName();
        }
    }

    return "";
}


string ProcurementManager::orderSupplierPartNumber(
    const ProcurementOrder& order) const
{
    if (materialManager == nullptr)
    {
        return "";
    }

    Material* material =
        materialManager->findMaterial(
            order.getMaterialID());

    if (material == nullptr)
    {
        return "";
    }

    string name = orderSupplierName(order);

    if (material->getSupplier() != nullptr &&
        material->getSupplier()->getName() == name)
    {
        return material->getSupplierPartNumber();
    }

    for (const auto& link : material->getAdditionalSuppliers())
    {
        if (link.supplier != nullptr &&
            link.supplier->getName() == name)
        {
            return link.supplierPartNumber;
        }
    }

    return "";
}


bool ProcurementManager::materialHasSupplier(
    const string& materialID,
    const string& supplierName) const
{
    if (materialManager == nullptr)
    {
        return false;
    }

    Material* material =
        materialManager->findMaterial(materialID);

    if (material == nullptr)
    {
        return false;
    }

    if (material->getSupplier() != nullptr &&
        material->getSupplier()->getName() == supplierName)
    {
        return true;
    }

    for (const auto& link : material->getAdditionalSuppliers())
    {
        if (link.supplier != nullptr &&
            link.supplier->getName() == supplierName)
        {
            return true;
        }
    }

    return false;
}


string ProcurementManager::setOrderSupplier(
    const string& id,
    const string& supplierName)
{
    bool found = false;

    for (const auto& order : orders)
    {
        if (order->getID() != id)
        {
            continue;
        }

        found = true;

        if (!materialHasSupplier(
                order->getMaterialID(), supplierName))
        {
            return "Material " + order->getMaterialID() +
                " cannot be bought from " + supplierName + ".";
        }
    }

    if (!found)
    {
        return "Procurement Order not found.";
    }

    for (const auto& order : orders)
    {
        if (order->getID() == id)
        {
            order->setSupplierName(
                sanitizeSupplierField(supplierName));
        }
    }

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT ORDER SUPPLIER CHANGED",
            "ID: " + id + " | Supplier: " + supplierName);
    }

    return "";
}


// ================================================================
// FIND ORDER
// ================================================================

ProcurementOrder* ProcurementManager::findOrder(
    const string& id)
{
    for (const auto& order : orders)
    {
        if (order->getID() == id)
        {
            return order.get();
        }
    }

    return nullptr;
}


ProcurementOrder* ProcurementManager::findOrder(
    const string& id,
    const string& materialID)
{
    for (const auto& order : orders)
    {
        if (order->getID() == id &&
            order->getMaterialID() == materialID)
        {
            return order.get();
        }
    }

    return nullptr;
}


vector<ProcurementOrder*> ProcurementManager::findOrderLines(
    const string& id)
{
    vector<ProcurementOrder*> lines;

    for (const auto& order : orders)
    {
        if (order->getID() == id)
        {
            lines.push_back(order.get());
        }
    }

    return lines;
}


// ================================================================
// CONFIRM ORDER
// ================================================================

bool ProcurementManager::confirmOrder(
    const string& id,
    const string& materialID,
    const string& confirmationDate,
    double confirmedQuantity)
{
    ProcurementOrder* order =
        findOrder(id, materialID);

    if (order == nullptr)
    {
        return false;
    }

    confirmedQuantity = roundQty(confirmedQuantity);

    if (confirmedQuantity <= 0)
    {
        return false;
    }

    order->setConfirmationDate(
        confirmationDate);

    order->setConfirmedQuantity(
        confirmedQuantity);

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT ORDER CONFIRMED",
            "ID: " + id +
            " | " + describeLineForHistory(*order) +
            " | Ordered Qty: " + formatQty(order->getOrderedQuantity()) +
            " | Confirmed Qty: " + formatQty(confirmedQuantity) +
            " | Confirmation Date: " + confirmationDate);
    }

    return true;
}


// ================================================================
// CHANGE CONFIRMED QUANTITY (confirmed orders only)
// ================================================================

bool ProcurementManager::changeConfirmedQuantity(
    const string& id,
    const string& materialID,
    double newQuantity,
    string& error,
    bool apply)
{
    ProcurementOrder* order =
        findOrder(id, materialID);

    if (order == nullptr)
    {
        error = "Procurement Order not found.";
        return false;
    }

    if (order->isCancelled() || order->isClosed())
    {
        error = "This order is cancelled or closed and cannot be modified.";
        return false;
    }

    if (order->getConfirmationDate().empty())
    {
        error = "This order is not confirmed yet - change its Qty in Open Orders.";
        return false;
    }

    newQuantity = roundQty(newQuantity);

    if (newQuantity <= 0)
    {
        error = "Confirmed Quantity must be greater than zero.";
        return false;
    }

    if (newQuantity < order->getTotalReceivedQuantity())
    {
        error =
            "Confirmed Quantity cannot be lower than what was already "
            "received (" + formatQty(order->getTotalReceivedQuantity()) + ").";
        return false;
    }

    double oldQuantity = order->getTargetQuantity();

    if (newQuantity == oldQuantity)
    {
        error = "The Confirmed Quantity is already " + formatQty(newQuantity) + ".";
        return false;
    }

    if (!apply)
    {
        return true;
    }

    order->setConfirmedQuantity(newQuantity);

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT QUANTITY CHANGED",
            "ID: " + id +
            " | " + describeLineForHistory(*order) +
            " | Confirmed Qty: " + formatQty(oldQuantity) +
            " -> " + formatQty(newQuantity) +
            " | Received: " + formatQty(order->getTotalReceivedQuantity()) +
            " | Status: " + order->getStatus());
    }

    return true;
}


// ================================================================
// CORRECT RECEIPT (Admin)
// ================================================================

bool ProcurementManager::correctReceipt(
    const string& id,
    const string& materialID,
    int receiptIndex,
    double newQuantity,
    bool removeAllowed,
    string& error,
    bool apply)
{
    ProcurementOrder* order =
        findOrder(id, materialID);

    if (order == nullptr)
    {
        error = "Procurement Order not found.";
        return false;
    }

    vector<ProcurementReceipt> receipts =
        order->getReceipts();

    if (receiptIndex < 0 ||
        receiptIndex >= (int)receipts.size())
    {
        error = "Receipt not found.";
        return false;
    }

    double oldQuantity =
        receipts[receiptIndex].receivedQuantity;

    newQuantity = roundQty(newQuantity);

    if (newQuantity < 0)
    {
        error = "Quantity cannot be negative.";
        return false;
    }

    if (newQuantity >= oldQuantity)
    {
        error =
            "A receipt can only be reduced (it is " +
            formatQty(oldQuantity) + ").";
        return false;
    }

    if (newQuantity == 0 && !removeAllowed)
    {
        error =
            "This receipt cannot be removed because a later receipt of "
            "the same material is already on an invoice. Enter a "
            "quantity above 0, or correct the invoice first.";
        return false;
    }

    if (inventoryManager == nullptr)
    {
        error = "Inventory is not available.";
        return false;
    }

    int warehouseID = order->getWarehouseID();

    if (inventoryManager->isWarehouseLocked(warehouseID))
    {
        error = "The Warehouse has an open inventory count - finish it first.";
        return false;
    }

    double difference = roundQty(oldQuantity - newQuantity);

    double stock =
        inventoryManager->stockOf(warehouseID, materialID);

    if (qtyLess(stock, difference))
    {
        error =
            "Only " + formatQty(stock) + " of " + materialID +
            " is in stock, but " + formatQty(difference) +
            " would have to be taken out - part of it was already used "
            "or moved.";
        return false;
    }

    if (!apply)
    {
        return true;
    }

    string receiptDate = receipts[receiptIndex].receiptDate;

    double totalBefore = order->getTotalReceivedQuantity();

    bool issued =
        inventoryManager->goodsIssue(
            warehouseID,
            materialID,
            difference,
            "Correction of " + id + ": receipt " + receiptDate + " " +
                formatQty(oldQuantity) + " -> " + formatQty(newQuantity),
            id,
            "RECEIPT CORRECTION");

    if (!issued)
    {
        error = "The stock could not be reduced.";
        return false;
    }

    if (newQuantity == 0)
    {
        receipts.erase(receipts.begin() + receiptIndex);
    }
    else
    {
        receipts[receiptIndex].receivedQuantity = newQuantity;
    }

    order->setReceipts(receipts);

    save();

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT RECEIPT CORRECTED",
            "ID: " + id +
            " | " + describeLineForHistory(*order) +
            " | Receipt Date: " + receiptDate +
            " | Received Qty: " + formatQty(oldQuantity) +
            " -> " + formatQty(newQuantity) +
            " | Total Received: " + formatQty(totalBefore) +
            " -> " + formatQty(order->getTotalReceivedQuantity()) +
            " / " + formatQty(order->getTargetQuantity()) +
            " | Status: " + order->getStatus(),
            "Admin correction");
    }

    return true;
}


// ================================================================
// RECEIVE ORDER
// ================================================================
// Adds a (possibly partial) receipt to the order and performs the
// matching Goods Receipt into the order's Warehouse, the same way
// the Goods Receipt module does.

bool ProcurementManager::receiveOrder(
    const string& id,
    const string& materialID,
    const string& receiptDate,
    double receivedQuantity,
    const string& comment)
{
    ProcurementOrder* order =
        findOrder(id, materialID);

    if (order == nullptr)
    {
        return false;
    }

    receivedQuantity = roundQty(receivedQuantity);

    if (receivedQuantity <= 0)
    {
        return false;
    }

    if (materialManager == nullptr ||
        inventoryManager == nullptr)
    {
        return false;
    }

    Material* material =
        materialManager->findMaterial(
            order->getMaterialID());

    if (material == nullptr)
    {
        return false;
    }

    bool receiptSuccess =
        inventoryManager->goodsReceipt(
            order->getWarehouseID(),
            material,
            receivedQuantity,
            "Procurement " + id +
                (comment.empty() ? "" : (" - " + comment)),
            id);

    if (!receiptSuccess)
    {
        return false;
    }

    order->addReceipt(
        receiptDate,
        receivedQuantity,
        sanitizeField(comment));

    save();

    // Order-level record of this delivery (the stock movement itself
    // is logged separately by the Goods Receipt above): who it came
    // from, how much of the order is in by now and what is still open.

    if (movementLogger != nullptr)
    {
        movementLogger->log(
            "PROCUREMENT RECEIPT",
            "ID: " + id +
            " | " + describeLineForHistory(*order) +
            " | Received Qty: " + formatQty(receivedQuantity) +
            " | Receipt Date: " + receiptDate +
            " | Total Received: " +
            formatQty(order->getTotalReceivedQuantity()) +
            " / " + formatQty(order->getTargetQuantity()) +
            " | Pending: " + formatQty(order->getPendingQuantity()) +
            " | Status: " + order->getStatus(),
            comment);
    }

    return true;
}


// ================================================================
// DELETE ORDER
// ================================================================

bool ProcurementManager::deleteOrder(
    const string& id,
    const string& materialID)
{
    for (auto it = orders.begin(); it != orders.end(); ++it)
    {
        if ((*it)->getID() == id &&
            (*it)->getMaterialID() == materialID)
        {
            if ((*it)->getTotalReceivedQuantity() > 0)
            {
                return false;
            }

            // Once a line has been confirmed by the supplier it is
            // part of the confirmed consecutive PRC record and must
            // not disappear - close/cancel it instead of deleting.
            if (!(*it)->getConfirmationDate().empty())
            {
                return false;
            }

            orders.erase(it);

            save();

            if (movementLogger != nullptr)
            {
                movementLogger->logSystemEvent(
                    "PROCUREMENT ORDER DELETED",
                    "ID: " + id + " | Material: " + materialID);
            }

            return true;
        }
    }

    return false;
}


// ================================================================
// CLOSE ORDER (mark still-pending lines as never fully arriving)
// ================================================================

bool ProcurementManager::closeOrder(
    const string& id)
{
    bool closedAny = false;

    for (const auto& order : orders)
    {
        if (order->getID() != id)
        {
            continue;
        }

        if (order->getPendingQuantity() <= 0)
        {
            continue;
        }

        // Recorded per line, with what never arrived (computed
        // before closing, while the line still counts as pending).

        if (movementLogger != nullptr)
        {
            movementLogger->log(
                "PROCUREMENT ORDER CLOSED (INCOMPLETE)",
                "ID: " + id +
                " | " + describeLineForHistory(*order) +
                " | Received: " +
                formatQty(order->getTotalReceivedQuantity()) +
                " / " + formatQty(order->getTargetQuantity()) +
                " | Not delivered: " +
                formatQty(order->getPendingQuantity()));
        }

        order->setClosed(true);

        closedAny = true;
    }

    if (!closedAny)
    {
        return false;
    }

    save();

    return true;
}


// ================================================================
// REOPEN ORDER (Admin: undo "Close Order" or "Cancel" on the lines)
// ================================================================

bool ProcurementManager::reopenOrder(
    const string& id)
{
    bool reopenedAny = false;

    for (const auto& order : orders)
    {
        if (order->getID() != id)
        {
            continue;
        }

        // A cancelled line (never confirmed) simply becomes an open
        // order again. Like the cancellation itself, this is not
        // written to the movement history.
        if (order->isCancelled())
        {
            order->setCancelled(false);

            reopenedAny = true;

            continue;
        }

        if (!order->isClosed())
        {
            continue;
        }

        if (movementLogger != nullptr)
        {
            movementLogger->log(
                "PROCUREMENT ORDER REOPENED",
                "ID: " + id +
                " | " + describeLineForHistory(*order) +
                " | Received: " +
                formatQty(order->getTotalReceivedQuantity()) +
                " / " + formatQty(order->getTargetQuantity()) +
                " | Pending again: " +
                formatQty(order->getPendingQuantity()));
        }

        order->setClosed(false);

        reopenedAny = true;
    }

    if (!reopenedAny)
    {
        return false;
    }

    save();

    return true;
}


// ================================================================
// CANCEL ORDER (mark every still-unconfirmed line as cancelled)
// ================================================================

bool ProcurementManager::cancelOrder(
    const string& id)
{
    bool cancelledAny = false;

    for (const auto& order : orders)
    {
        if (order->getID() != id)
        {
            continue;
        }

        // Only lines never confirmed by the supplier can be
        // cancelled - a confirmed line is closed instead.
        if (!order->getConfirmationDate().empty())
        {
            continue;
        }

        order->setCancelled(true);

        cancelledAny = true;
    }

    if (!cancelledAny)
    {
        return false;
    }

    // Cancellations are deliberately not written to the movement
    // history - see data/movement_ledger.csv.

    save();

    return true;
}


// ================================================================
// SET ESTIMATED RECEIPT DATE (one date for the whole order)
// ================================================================

bool ProcurementManager::setEstimatedReceiptDate(
    const string& id,
    const string& date)
{
    bool updatedAny = false;

    for (const auto& order : orders)
    {
        if (order->getID() != id)
        {
            continue;
        }

        if (order->isClosed() ||
            order->isCancelled() ||
            order->getPendingQuantity() <= 0)
        {
            continue;
        }

        order->setEstimatedReceiptDate(
            sanitizeField(date));

        updatedAny = true;
    }

    if (!updatedAny)
    {
        return false;
    }

    save();

    return true;
}


// ================================================================
// GET ORDERS
// ================================================================

const vector<unique_ptr<ProcurementOrder>>&
ProcurementManager::getOrders() const
{
    return orders;
}


// ================================================================
// SAVE
// ================================================================
// Plain text format, one line per order:
//
// id|productID|materialID|materialName|warehouseID|orderDate|
//   orderedQuantity|comment|confirmationDate|confirmedQuantity|
//   receipts|projectionID|closed|cancelled|estimatedReceiptDate
//
// materialName: snapshot of the Material's name at order time, kept
//   alongside materialID so the file reads on its own even if the
//   Material is later renamed or removed from the catalog. Older
//   rows saved before this field existed have no materialName here -
//   load() tells the two layouts apart (see isAllDigits() above); the
//   name itself is backfilled from the current Material catalog right
//   here in save() (not in load()) because load() runs at program
//   startup, before materials have been imported from the Excel file,
//   so the catalog is not ready yet - save() runs later, after every
//   Procurement action, by which point it is.
// receipts: each as "date,quantity,comment", several joined by "~"
// closed: "1" if closeOrder() was used on this line, else "0"
// cancelled: "1" if cancelOrder() was used on this line, else "0"
// estimatedReceiptDate: optional "YYYY-MM-DD", empty if not set;
//   rows saved before this field existed simply have no such column
// supplierName: Supplier the order was placed with (empty = the
//   Material's primary Supplier); appended after estimatedReceiptDate

bool ProcurementManager::save()
{
    ofstream file(filename);

    if (!file.is_open())
    {
        return false;
    }

    // Backfill materialName for any order still missing it (either a
    // pre-materialName row just loaded, or one created before the
    // Material catalog was imported) now that the catalog is likely
    // populated.
    if (materialManager != nullptr)
    {
        for (const auto& order : orders)
        {
            if (!order->getMaterialName().empty())
            {
                continue;
            }

            Material* material =
                materialManager->findMaterial(
                    order->getMaterialID());

            if (material != nullptr)
            {
                order->setMaterialName(
                    material->getName());
            }
        }
    }

    for (const auto& order : orders)
    {
        string receiptsField = "";

        const auto& receipts =
            order->getReceipts();

        for (size_t i = 0; i < receipts.size(); i++)
        {
            if (i > 0)
            {
                receiptsField += "~";
            }

            receiptsField +=
                receipts[i].receiptDate + "," +
                formatQty(receipts[i].receivedQuantity) + "," +
                receipts[i].comment;
        }

        file << order->getID() << "|"
            << order->getProductID() << "|"
            << order->getMaterialID() << "|"
            << order->getMaterialName() << "|"
            << order->getWarehouseID() << "|"
            << order->getOrderDate() << "|"
            << formatQty(order->getOrderedQuantity()) << "|"
            << order->getComment() << "|"
            << order->getConfirmationDate() << "|"
            << formatQty(order->getConfirmedQuantity()) << "|"
            << receiptsField << "|"
            << order->getProjectionID() << "|"
            << (order->isClosed() ? "1" : "0") << "|"
            << (order->isCancelled() ? "1" : "0") << "|"
            << order->getEstimatedReceiptDate() << "|"
            << (order->getSupplierName().empty() ?
                string() : orderSupplierName(*order))
            << endl;
    }

    file.close();

    return true;
}


// ================================================================
// LOAD
// ================================================================

bool ProcurementManager::load()
{
    ifstream file(filename);

    if (!file.is_open())
    {
        // No file yet - not an error, just nothing to load.
        return true;
    }

    orders.clear();

    int highestNumber = 0;

    string line;

    while (getline(file, line))
    {
        if (line.empty())
        {
            continue;
        }

        vector<string> fields =
            splitBy(line, '|');

        if (fields.size() < 9)
        {
            continue;
        }

        // Rows saved before materialName existed have warehouseID
        // (a plain number) at index 3; current rows have materialName
        // (free text) there instead, shifting everything after it by
        // one - see isAllDigits() and the format comment on save().
        bool hasMaterialName =
            fields.size() > 3 &&
            !isAllDigits(fields[3]);

        int base =
            hasMaterialName ? 1 : 0;

        if (fields.size() < (size_t)(9 + base))
        {
            continue;
        }

        auto order = make_unique<ProcurementOrder>(
            fields[0],
            fields[1],
            fields[2],
            atoi(fields[3 + base].c_str()),
            fields[4 + base],
            parseQty(fields[5 + base]),
            fields[6 + base]);

        order->setMaterialName(
            hasMaterialName ? fields[3] : "");

        order->setConfirmationDate(
            fields[7 + base]);

        order->setConfirmedQuantity(
            parseQty(fields[8 + base]));

        if (fields.size() > (size_t)(9 + base) &&
            !fields[9 + base].empty())
        {
            vector<string> receiptTokens =
                splitBy(fields[9 + base], '~');

            for (const string& token : receiptTokens)
            {
                vector<string> receiptFields =
                    splitBy(token, ',');

                if (receiptFields.size() < 2)
                {
                    continue;
                }

                string receiptComment =
                    receiptFields.size() > 2 ?
                    receiptFields[2] : "";

                order->addReceipt(
                    receiptFields[0],
                    parseQty(receiptFields[1]),
                    receiptComment);
            }
        }

        if (fields.size() > (size_t)(10 + base))
        {
            order->setProjectionID(
                fields[10 + base]);
        }

        if (fields.size() > (size_t)(11 + base))
        {
            order->setClosed(
                fields[11 + base] == "1");
        }

        if (fields.size() > (size_t)(12 + base))
        {
            order->setCancelled(
                fields[12 + base] == "1");
        }

        if (fields.size() > (size_t)(13 + base))
        {
            order->setEstimatedReceiptDate(
                fields[13 + base]);
        }

        if (fields.size() > (size_t)(14 + base))
        {
            order->setSupplierName(
                fields[14 + base]);
        }

        // Backfill the name for a pre-materialName row from the
        // current Material catalog, so it reads correctly right away
        // and the row upgrades itself to the new layout on next save.
        if (!hasMaterialName &&
            materialManager != nullptr)
        {
            Material* material =
                materialManager->findMaterial(
                    order->getMaterialID());

            if (material != nullptr)
            {
                order->setMaterialName(
                    material->getName());
            }
        }

        // Track the highest existing "PRC-######" number so new
        // orders keep counting up instead of reusing IDs.

        string idNumberPart =
            fields[0].size() > 4 ?
            fields[0].substr(4) : "";

        int idNumber =
            atoi(idNumberPart.c_str());

        if (idNumber > highestNumber)
        {
            highestNumber = idNumber;
        }

        orders.push_back(
            std::move(order));
    }

    file.close();

    nextNumber = highestNumber + 1;

    return true;
}


// ================================================================
// CLEAR
// ================================================================

void ProcurementManager::clear()
{
    orders.clear();

    nextNumber = 1;

    orderConfirmationPaths.clear();
    lieferscheinPaths.clear();
}


// ================================================================
// PROCUREMENT DOCUMENTS (Order Confirmation / Lieferschein)
// ================================================================
// One line per document: "type|id|path", where type is either
// "confirmation" (at most one per id - a new one replaces the
// previous line) or "delivery" (any number per id, one per line, in
// the order they were added - a new one is always an extra line,
// never a replacement). Kept in its own file so the orders file's
// format never has to change for this.

bool ProcurementManager::setOrderConfirmationPath(
    const string& id,
    const string& path)
{
    if (id.empty())
    {
        return false;
    }

    if (path.empty())
    {
        orderConfirmationPaths.erase(id);
    }
    else
    {
        orderConfirmationPaths[id] = path;
    }

    return saveDocuments();
}


bool ProcurementManager::addLieferscheinPath(
    const string& id,
    const string& path)
{
    if (id.empty() || path.empty())
    {
        return false;
    }

    lieferscheinPaths[id].push_back(path);

    return saveDocuments();
}


bool ProcurementManager::removeLieferscheinPath(
    const string& id,
    size_t index)
{
    auto it = lieferscheinPaths.find(id);

    if (it == lieferscheinPaths.end() ||
        index >= it->second.size())
    {
        return false;
    }

    it->second.erase(it->second.begin() + index);

    if (it->second.empty())
    {
        lieferscheinPaths.erase(it);
    }

    return saveDocuments();
}


string ProcurementManager::getOrderConfirmationPath(
    const string& id) const
{
    auto it = orderConfirmationPaths.find(id);

    return (it != orderConfirmationPaths.end()) ? it->second : "";
}


vector<string> ProcurementManager::getLieferscheinPaths(
    const string& id) const
{
    auto it = lieferscheinPaths.find(id);

    return (it != lieferscheinPaths.end()) ? it->second : vector<string>();
}


bool ProcurementManager::saveDocuments()
{
    ofstream file(documentsFilename);

    if (!file.is_open())
    {
        return false;
    }

    for (const auto& entry : orderConfirmationPaths)
    {
        file << "confirmation|"
            << sanitizeField(entry.first) << "|"
            << sanitizeField(entry.second)
            << endl;
    }

    for (const auto& entry : lieferscheinPaths)
    {
        for (const string& path : entry.second)
        {
            file << "delivery|"
                << sanitizeField(entry.first) << "|"
                << sanitizeField(path)
                << endl;
        }
    }

    file.close();

    return true;
}


bool ProcurementManager::loadDocuments()
{
    ifstream file(documentsFilename);

    if (!file.is_open())
    {
        // No documents file yet - nothing attached anywhere so far.

        return true;
    }

    orderConfirmationPaths.clear();
    lieferscheinPaths.clear();

    string line;

    while (getline(file, line))
    {
        if (line.empty())
        {
            continue;
        }

        vector<string> fields =
            splitBy(line, '|');

        if (fields.size() < 2)
        {
            continue;
        }

        const string& type = fields[0];
        const string& id = fields[1];

        string path =
            fields.size() > 2 ? fields[2] : "";

        if (path.empty())
        {
            continue;
        }

        if (type == "confirmation")
        {
            orderConfirmationPaths[id] = path;
        }
        else if (type == "delivery")
        {
            lieferscheinPaths[id].push_back(path);
        }
        else
        {
            // Legacy pre-multi-lieferschein format, written before
            // this "type|id|path" layout existed:
            // "id|orderConfirmationPath|lieferscheinPath" - here
            // fields[0] is actually the PRC id (not a type keyword),
            // fields[1] the Order Confirmation path, fields[2] (if
            // any) the single Lieferschein path of that time.

            const string& legacyID = fields[0];

            string legacyConfirmationPath =
                fields.size() > 1 ? fields[1] : "";

            string legacyLieferscheinPath =
                fields.size() > 2 ? fields[2] : "";

            if (!legacyConfirmationPath.empty())
            {
                orderConfirmationPaths[legacyID] =
                    legacyConfirmationPath;
            }

            if (!legacyLieferscheinPath.empty())
            {
                lieferscheinPaths[legacyID].push_back(
                    legacyLieferscheinPath);
            }
        }
    }

    file.close();

    return true;
}
