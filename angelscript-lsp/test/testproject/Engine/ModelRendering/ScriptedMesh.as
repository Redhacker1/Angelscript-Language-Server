
using namespace IrrAPI::Rendering;
shared class ScriptedMesh : IRenderableInterface
{

    IrrAPI::Rendering::VertexBuffer@ vertexBuffer;
    IrrAPI::Rendering::IndexBuffer@ indexBuffer;
    EPrimitiveType primitiveType = EPrimitiveType::Triangles;

    Material material = Material();

    aabb3df boundingBox;

    Material& getMaterial() { return material; }
    const Material& getMaterial() const { return material; }

    /* Implements IRenderableInterface */
    const aabb3df& getBoundingBox() const { return boundingBox; }
    void setBoundingBox(const aabb3df&in box) { boundingBox = box; }

    void recalculateBoundingBox()
    {
        Span<uint16>@ mappedIndices = @indexBuffer != null ? indexBuffer.Map() : null;
        Span<Vertex3D>@ mappedVerts = vertexBuffer.Map();

        auto iters = @mappedIndices != null ? mappedIndices.length() : mappedVerts.length();

        for(uint i = 0; i < iters; i++)
        {
            int idx = @mappedIndices != null ? mappedIndices[i] : i;
            vector3df pos = mappedVerts[idx].Position;
            if(i == 0)
                boundingBox = aabb3df(pos, pos);
            else
                boundingBox.addInternalPoint(pos);
        }
    }

    void setVertices(Span<Vertex3D>@ vertices)
    {
        if(@vertexBuffer == null)
            @vertexBuffer = GetVideoDriver().CreateVertexBuffer();
        vertexBuffer.BufferData(vertices);
        recalculateBoundingBox();
    }

    void setIndices(Span<uint16>@ indices)
    {
        if(@indexBuffer == null)
            @indexBuffer = GetVideoDriver().CreateIndexBuffer();
        indexBuffer.BufferData(indices);
    }


    /* Implements IRenderableInterface */
    void Draw(VideoDriver@ driver)
    {
        driver.setMaterial(material);
        int drawSize = @indexBuffer != null ? indexBuffer.Size() : vertexBuffer.Size();
        driver.drawVertexBufferList(vertexBuffer, indexBuffer, drawSize, primitiveType); // Hardcode draw size divisor for now...
    }
}