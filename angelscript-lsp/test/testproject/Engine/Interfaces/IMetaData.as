interface IMetaData : ISerializable
{
    int GetMetadataTypeID() const;
    string GetMetadataTypeName() const;
}