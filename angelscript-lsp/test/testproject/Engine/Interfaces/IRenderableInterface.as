using namespace IrrAPI::Rendering;

shared interface IRenderableInterface
{
    const aabb3df& getBoundingBox() const;

    void Draw(VideoDriver@ driver);

    //void TestMethod();
}